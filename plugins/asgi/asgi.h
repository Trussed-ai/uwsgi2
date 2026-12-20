#include "../python/uwsgi_python.h"
#include "llhttp/llhttp.h"

/*

	ASGI loop engine

	The worker runs one asyncio event loop. Connections are accepted, parsed
	and answered from loop callbacks, and the application is a coroutine
	driven by an asyncio Task: no C stack is ever suspended, so no
	greenlet/ugreen is involved.

	A connection uses one uWSGI core (struct wsgi_request) for as long as it
	is open; the requests of a keep-alive connection reuse that core.

*/

extern struct uwsgi_server uwsgi;
extern struct uwsgi_python up;

// each request's task is given its own context (Task(..., context=), loop.create_task(..., context=))
#if PY_VERSION_HEX < 0x030b0000
#error "the asgi plugin needs Python 3.11 or newer"
#endif

// connection states
#define ASGI_FREE	0
// waiting for (the rest of) a request head
#define ASGI_HEAD	1
// a request is being served
#define ASGI_ACTIVE	2

// what an asgi_callable does when called
#define ASGI_CB_READ		0
#define ASGI_CB_WRITE		1
#define ASGI_CB_ACCEPT		2
#define ASGI_CB_RECEIVE		3
#define ASGI_CB_SEND		4
#define ASGI_CB_TASK_DONE	5
#define ASGI_CB_SWEEP		6
#define ASGI_CB_STOP		7
#define ASGI_CB_SIGNAL		8
#define ASGI_CB_POLL		9
#define ASGI_CB_WS_RECEIVE	10
#define ASGI_CB_WS_SEND		11
#define ASGI_CB_FLUSH		12

// send() waits for the socket once this much output is queued
#define ASGI_OUT_HIGH	(64 * 1024)
// the socket is not read while this much request body waits for receive()
#define ASGI_IN_HIGH	(1024 * 1024)

/*
	Write batching: response chunks and websocket messages wait in the
	output buffer until the application is about to wait (or its turn of the
	event loop ends), and go out together in one system call.
*/
// a batch is written as soon as it reaches this size
#define ASGI_BATCH_MAX		(32 * 1024)
// bigger writes are not copied: they go out at once, after what is batched
#define ASGI_BATCH_DIRECT	(8 * 1024)

/*
	Files (http.response.pathsend, static-map): a small one is read into the
	output buffer and leaves with the response head in one system call; a
	bigger one goes from the page cache to the socket with sendfile().
*/
#define ASGI_FILE_INLINE	(32 * 1024)
// a connection sends at most this much of a file per turn of the event loop
#define ASGI_FILE_BUDGET	(4 * 1024 * 1024)

// websocket states
// the handshake is not answered yet
#define ASGI_WS_CONNECTING	1
#define ASGI_WS_OPEN		2
// a close frame has been sent and the peer's one is awaited
#define ASGI_WS_CLOSING		3

// seconds a peer has to complete a closing handshake
#define ASGI_WS_CLOSE_TIMEOUT	10

// a queue of bytes: the content is buf[pos..len)
struct asgi_buf {
	char *buf;
	size_t pos;
	size_t len;
	size_t cap;
};

struct asgi_msg;

// a header of the request head being parsed: offsets in wsgi_req->proto_parser_buf
struct asgi_hdr {
	uint32_t name;
	uint32_t name_len;
	uint32_t value;
	uint32_t value_len;
};

struct asgi_conn {
	int id;
	int fd;
	struct wsgi_request *wsgi_req;
	uint8_t state;
	// identifies the current request: receive()/send() of older ones are stale
	uint64_t gen;
	// seconds: an idle or half-received head is dropped after it (0 = never)
	time_t deadline;
	// the events the descriptor is registered for in the engine's own poller
	uint32_t polled;

	// connection flags
	unsigned int reading:1;
	unsigned int writing:1;
	unsigned int in_process:1;
	unsigned int is_http:1;
	// a request has started arriving (ASGI_HEAD)
	unsigned int req_started:1;

	// request flags (cleared for each request)
	unsigned int http11:1;
	unsigned int keepalive:1;
	unsigned int expect_continue:1;
	unsigned int body_chunked:1;
	unsigned int body_complete:1;
	unsigned int body_eof_delivered:1;
	// the request body is malformed
	unsigned int body_error:1;
	unsigned int head_only:1;
	unsigned int response_started:1;
	unsigned int head_sent:1;
	unsigned int response_complete:1;
	unsigned int chunked_out:1;
	unsigned int has_content_length:1;
	unsigned int has_connection:1;
	unsigned int has_date:1;
	unsigned int no_body:1;
	unsigned int disconnected:1;
	// what the request head says about a websocket handshake
	unsigned int req_upgrade:1;
	unsigned int req_conn_upgrade:1;
	unsigned int req_ws_v13:1;
	// the request is a websocket
	unsigned int ws:1;
	unsigned int ws_connect_delivered:1;
	// the application has (or does not need) its websocket.disconnect
	unsigned int ws_disconnect_queued:1;
	// out holds batched bytes that no write has been attempted for (never while writing)
	unsigned int batched:1;
	// on the list of connections to flush (uasgi.dirty)
	unsigned int dirty:1;
	// a file is being sent: it follows what is in out (file_* below)
	unsigned int sending_file:1;
	// sendfile() does not work for that file: it is read and written
	unsigned int file_copy:1;
	// the request was answered by uWSGI's static file serving
	unsigned int is_static:1;
	struct asgi_conn *next_dirty;

	// the value of the application's Content-Length header (has_content_length)
	uint64_t resp_cl;

	// the file being sent: what is left of it, and the bytes that follow it
	int file_fd;
	uint64_t file_pos;
	uint64_t file_left;
	char file_tail[8];
	uint8_t file_tail_len;
	// seconds: a response whose writing makes no progress is dropped after it (0 = not writing)
	time_t write_deadline;

	// request body still to come (uwsgi sockets: Content-Length framing)
	uint64_t body_remaining;

	/*
		HTTP sockets: llhttp parses the request stream, head and body. The
		head is read into wsgi_req->proto_parser_buf and the callbacks note
		where its parts are (offsets), for the scope and the request vars.
	*/
	llhttp_t parser;
	// bytes of proto_parser_buf llhttp has parsed
	uint32_t head_parsed;
	uint32_t method;
	uint32_t method_len;
	uint32_t url;
	uint32_t url_len;
	struct asgi_hdr *hdrs;
	uint16_t nhdrs;
	uint16_t hdrs_cap;
	// what the last header callback was about (0 none, 1 name, 2 value)
	uint8_t hdr_state;
	unsigned int head_done:1;
	// the PROXY protocol line of the connection has been taken (--enable-proxy-protocol)
	unsigned int proxy_done:1;
	// the PROXY line named the client: it is the scope's client (and server)
	unsigned int proxied:1;
	// the request is refused with this status before it reaches the application
	uint16_t head_status;
	// the client's address, as REMOTE_ADDR (or what the PROXY line says)
	char remote_addr[INET6_ADDRSTRLEN + 1];
	uint8_t remote_addr_len;
	char remote_port[6];
	uint8_t remote_port_len;
	// the PROXY line's destination, as SERVER_ADDR and SERVER_PORT
	char server_addr[INET6_ADDRSTRLEN + 1];
	uint8_t server_addr_len;
	char server_port[6];
	uint8_t server_port_len;

	// websocket
	uint8_t ws_state;
	// how the connection ended, for the application
	uint16_t ws_code;
	PyObject *ws_reason;
	struct uwsgi_websocket_decoder *ws_decoder;
	// messages not yet taken by receive(), and the size of their payloads
	struct asgi_msg *ws_head;
	struct asgi_msg *ws_tail;
	size_t ws_queued;
	// the application's receive(): it inherits the queue when the connection ends
	PyObject *ws_receive;
	time_t ws_last_ping;
	time_t ws_last_pong;
	// CLOSING: when to stop waiting for the peer
	time_t ws_deadline;
	// messages and payload bytes, for the request log
	uint64_t ws_in_msgs;
	uint64_t ws_in_bytes;
	uint64_t ws_out_msgs;
	uint64_t ws_out_bytes;

	// decoded request body not yet taken by receive()
	struct asgi_buf in;
	// bytes read past the end of the current request
	struct asgi_buf carry;
	// response bytes the socket did not take yet, or batched ones
	struct asgi_buf out;

	// event loop callbacks bound to this connection (created once)
	PyObject *read_cb;
	PyObject *write_cb;
	// futures a receive() and a send() call are waiting on
	PyObject *recv_fut;
	PyObject *drain_fut;
	// ("host", port) of both ends, valid while the connection is open
	PyObject *client;
	PyObject *server;
	// is the client of the connection a trusted proxy (-1: not known yet)
	int8_t client_trusted;
};

struct asgi_callable {
	PyObject_HEAD
	vectorcallfunc vectorcall;
	int kind;
	struct asgi_conn *conn;
	uint64_t gen;
	void *ptr;
	int arg;
};

struct uwsgi_asgi {
	// options
	char *app;
	char *loop_name;
	int keepalive_timeout;
	int no_lifespan;
	int no_eager;
	int loop_poll;
	char *forwarded_allow_ips;
	int no_proxy_headers;
	int no_write_batching;
	int no_ws_open_log;
	// seconds without any progress in writing a response before the connection is dropped (0 = never)
	int write_timeout;
	// X-Forwarded-For and X-Forwarded-Proto are honoured from someone
	int proxy_headers;

	int app_id;
	PyObject *callable;

	struct asgi_conn *conns;
	int nconns;
	// requests being served
	int busy;
	int accept_paused;
	int stopping;
	int exit_code;
	// the engine's own poller (-1 when the event loop watches the descriptors)
	int epfd;

	PyObject *loop;
	PyObject *add_reader;
	PyObject *remove_reader;
	PyObject *add_writer;
	PyObject *remove_writer;
	PyObject *create_future;
	PyObject *create_task;
	PyObject *call_later;
	PyObject *call_soon;
	// the request of the running task: its receive() callable (see asgi_current_wsgi_req)
	PyObject *request_var;
	// the engine's context when serving starts: every request's context is a copy of it
	PyObject *base_ctx;
	// connections with batched output, and the callback that writes it
	struct asgi_conn *dirty;
	PyObject *flush_cb;
	int flush_scheduled;
	PyObject *task_type;
	// Task(coro, loop=, eager_start=True, context=), loop.create_task(coro, context=)
	PyObject *task_kwnames;
	PyObject *create_task_kwnames;
	// strong references to the running tasks
	PyObject *tasks;
	PyObject *lifespan;
	PyObject *close_loop;
	// the main task of the loop while it serves requests (lifespan.c)
	PyObject *serving;
	PyObject *state;
	PyObject *sweep_cb;

	// the awaitable returned when there is nothing to wait for
	PyObject *done;

	PyObject *asgi_info;
	PyObject *empty_bytes;
	PyObject *empty_str;

	// interned strings
	PyObject *s_type;
	PyObject *s_asgi;
	PyObject *s_http_version;
	PyObject *s_method;
	PyObject *s_scheme;
	PyObject *s_path;
	PyObject *s_raw_path;
	PyObject *s_query_string;
	PyObject *s_root_path;
	PyObject *s_headers;
	PyObject *s_client;
	PyObject *s_server;
	PyObject *s_state;
	PyObject *s_status;
	PyObject *s_body;
	PyObject *s_more_body;
	PyObject *s_http;
	PyObject *s_https;
	PyObject *s_http_request;
	PyObject *s_http_disconnect;
	PyObject *s_1_1;
	PyObject *s_1_0;
	PyObject *s_get;
	PyObject *s_post;
	PyObject *s_done;
	PyObject *s_cancelled;
	PyObject *s_exception;
	PyObject *s_set_result;
	PyObject *s_add_done_callback;
	PyObject *s_websocket;
	PyObject *s_ws;
	PyObject *s_wss;
	PyObject *s_websocket_connect;
	PyObject *s_websocket_receive;
	PyObject *s_websocket_disconnect;
	PyObject *s_text;
	PyObject *s_bytes;
	PyObject *s_code;
	PyObject *s_reason;
	PyObject *s_subprotocol;
	PyObject *s_subprotocols;
	PyObject *s_extensions;
	PyObject *s_uasgi;
	PyObject *s_start_time;
	PyObject *s_websocket_http_response;
	PyObject *s_http_response_pathsend;

	// uWSGI's clock is not Unix time (--clock monotonic): Unix time minus the clock, in microseconds
	int clock_not_unix;
	int64_t clock_offset;

	time_t date_at;
	char date[32];

	llhttp_settings_t llhttp_settings;
	// headers a request head can have (the request vars must fit in --max-vars)
	uint16_t max_headers;
};

extern struct uwsgi_asgi uasgi;

// types.c
int asgi_types_init(void);
PyObject *asgi_callable_new(int, struct asgi_conn *);
PyObject *asgi_ready_new(PyObject *);
struct asgi_conn *asgi_callable_conn(PyObject *, uint64_t *);

// conn.c
void asgi_conn_setup(struct asgi_conn *, struct wsgi_request *);
void asgi_conn_on_readable(struct asgi_conn *);
void asgi_conn_on_writable(struct asgi_conn *);
void asgi_conn_start_read(struct asgi_conn *);
void asgi_conn_stop_read(struct asgi_conn *);
int asgi_conn_writev(struct asgi_conn *, struct iovec *, int);
int asgi_conn_write(struct asgi_conn *, struct iovec *, int);
int asgi_conn_flush(struct asgi_conn *);
void asgi_flush_all(void);
void asgi_conn_drop(struct asgi_conn *);
void asgi_conn_hangup(struct asgi_conn *);
void asgi_conn_process(struct asgi_conn *);
void asgi_request_finish(struct asgi_conn *, int);
void asgi_future_resolve(PyObject **, PyObject *);
int asgi_conn_send_file(struct asgi_conn *, int, int, uint64_t, uint64_t, const char *, size_t);
void asgi_conn_hook_socket(struct uwsgi_socket *);
int asgi_buf_append(struct asgi_buf *, const char *, size_t);
int asgi_buf_prepend(struct asgi_buf *, const char *, size_t);
void asgi_buf_reset(struct asgi_buf *);

static inline size_t asgi_buf_len(struct asgi_buf *ab) {
	return ab->len - ab->pos;
}

static inline void asgi_buf_consume(struct asgi_buf *ab, size_t n) {
	ab->pos += n;
	if (ab->pos == ab->len) {
		ab->pos = 0;
		ab->len = 0;
	}
}

// http.c
void asgi_http_parser_init(void);
void asgi_http_conn_setup(struct asgi_conn *);
int asgi_http_head_feed(struct asgi_conn *, size_t);
void asgi_http_dispatch(struct asgi_conn *);
size_t asgi_http_body_feed(struct asgi_conn *, const char *, size_t);
void asgi_http_input(struct asgi_conn *, const char *, size_t);
PyObject *asgi_http_receive(struct asgi_conn *, uint64_t);
PyObject *asgi_http_send(struct asgi_conn *, uint64_t, PyObject *);
void asgi_http_task_finished(struct asgi_conn *, uint64_t, PyObject *);
PyObject *asgi_http_disconnect_message(void);
PyObject *asgi_http_send_start(struct asgi_conn *, PyObject *);
PyObject *asgi_http_send_body(struct asgi_conn *, PyObject *);
int asgi_http_add_headers(struct asgi_conn *, PyObject *);
void asgi_http_error_response(struct asgi_conn *, int, char *, char *, char *);
PyObject *asgi_http_send_pathsend(struct asgi_conn *, PyObject *);
int asgi_bytes_view(PyObject *, char **, size_t *, Py_buffer *, int *);

// ws.c
int asgi_ws_scope(struct asgi_conn *, PyObject *);
void asgi_ws_begin(struct asgi_conn *, PyObject *);
void asgi_ws_input(struct asgi_conn *, const char *, size_t);
PyObject *asgi_ws_receive(struct asgi_callable *);
PyObject *asgi_ws_send(struct asgi_conn *, uint64_t, PyObject *);
void asgi_ws_finish(struct asgi_conn *);
void asgi_ws_task_finished(struct asgi_conn *, int);
void asgi_ws_going_away(struct asgi_conn *);
void asgi_ws_tick(struct asgi_conn *, time_t);
void asgi_ws_free_messages(struct asgi_msg *);

// proxy.c
void asgi_proxy_init(void);
int asgi_proxy_trusted(const char *, size_t);
int asgi_proxy_trusted_unix(void);
int asgi_proxy_client(char *, size_t, char **, size_t *, long *);
PyObject *asgi_proxy_scheme(char *, size_t, int);

// lifespan.c
int asgi_lifespan_startup(void);
void asgi_lifespan_shutdown(void);
void asgi_loop_close(void);

// asgi.c
void asgi_accept(struct uwsgi_socket *);
void asgi_accept_resume(void);
void asgi_sweep(void);
void asgi_clock_sync(void);
void asgi_poll(void);
void asgi_stop(int);
void asgi_check_stopped(void);
void asgi_print_exception(const char *);
