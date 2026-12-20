#include "asgi.h"

/*

	ASGI loop engine: plugin glue, the event loop, accepting and stopping.

	--asgi module:callable loads the application and selects this engine.
	Each open connection takes one core, so --async sets how many
	connections a worker can hold (1024 when not given).

*/

struct uwsgi_asgi uasgi;

#define ASGI_MAX_LISTENERS 64

static struct asgi_listener {
	struct uwsgi_socket *uwsgi_sock;
	PyObject *cb;
} asgi_listeners[ASGI_MAX_LISTENERS];
static int asgi_listeners_cnt = 0;

static void uwsgi_opt_asgi(char *opt, char *value, void *none) {
	uasgi.app = value;
	uwsgi.loop = "asgi";
	if (uwsgi.async < 2) {
		uwsgi.async = 1024;
	}
}

static struct uwsgi_option asgi_options[] = {
	{"asgi", required_argument, 0, "load an ASGI application (module:callable) and serve it with the asgi loop engine", uwsgi_opt_asgi, NULL, UWSGI_OPT_THREADS},
	{"asgi-loop", required_argument, 0, "event loop of the asgi engine: auto (default, uvloop when it can be imported), uvloop or asyncio", uwsgi_opt_set_str, &uasgi.loop_name, 0},
	{"asgi-keepalive", required_argument, 0, "seconds an idle HTTP keep-alive connection is kept open (default 5)", uwsgi_opt_set_int, &uasgi.keepalive_timeout, 0},
	{"asgi-no-lifespan", no_argument, 0, "do not run the ASGI lifespan protocol", uwsgi_opt_true, &uasgi.no_lifespan, 0},
	{"asgi-loop-poll", no_argument, 0, "let the event loop watch every connection (add_reader/add_writer) instead of the engine's own epoll set", uwsgi_opt_true, &uasgi.loop_poll, 0},
	{"asgi-forwarded-allow-ips", required_argument, 0, "proxies whose X-Forwarded-For and X-Forwarded-Proto are trusted: addresses and networks separated by commas, \"unix\" for clients of unix sockets, \"*\" for anyone (default: $FORWARDED_ALLOW_IPS, else 127.0.0.1,::1,unix)", uwsgi_opt_set_str, &uasgi.forwarded_allow_ips, 0},
	{"asgi-no-proxy-headers", no_argument, 0, "ignore X-Forwarded-For and X-Forwarded-Proto", uwsgi_opt_true, &uasgi.no_proxy_headers, 0},
	{"asgi-no-eager", no_argument, 0, "start each request task through the event loop instead of running it at once", uwsgi_opt_true, &uasgi.no_eager, 0},
	{"asgi-no-ws-open-log", no_argument, 0, "do not log a line when a WebSocket is accepted (its request line is logged when it closes)", uwsgi_opt_true, &uasgi.no_ws_open_log, 0},
	{"asgi-no-write-batching", no_argument, 0, "write every response chunk and websocket message at once, instead of batching what the application sends in one turn of the event loop", uwsgi_opt_true, &uasgi.no_write_batching, 0},
	{"asgi-write-timeout", required_argument, 0, "seconds a response can wait for the client to read any of it before the connection is dropped (default 60, 0 = never)", uwsgi_opt_set_int, &uasgi.write_timeout, 0},
	{0, 0, 0, 0, 0, 0, 0},
};

void asgi_print_exception(const char *where) {
	if (!PyErr_Occurred())
		return;
	// PyErr_Print() would end the process
	if (PyErr_ExceptionMatches(PyExc_SystemExit)) {
		PyErr_Clear();
		uwsgi_log("[asgi] SystemExit raised in %s\n", where);
		return;
	}
	uwsgi_log("[asgi] error in %s:\n", where);
	PyErr_Print();
}

static void asgi_gil_get() {
	pthread_setspecific(up.upt_gil_key, (void *) PyGILState_Ensure());
}

static void asgi_gil_release() {
	PyGILState_Release((PyGILState_STATE) pthread_getspecific(up.upt_gil_key));
}

// uWSGI code that wants to wait for a socket must fail instead of blocking the loop
static int asgi_wait_hook(int fd, int timeout) {
	return -1;
}

static void asgi_loop_call(PyObject *method, PyObject *a, PyObject *b) {
	PyObject *ret = PyObject_CallFunctionObjArgs(method, a, b, NULL);
	if (!ret) {
		asgi_print_exception("event loop call");
		return;
	}
	Py_DECREF(ret);
}

static void asgi_listen(int enable) {
	int i;
	for (i = 0; i < asgi_listeners_cnt; i++) {
#ifdef __linux__
		if (uasgi.epfd > -1) {
			struct epoll_event ee;
			memset(&ee, 0, sizeof(struct epoll_event));
			ee.events = EPOLLIN;
			ee.data.ptr = &asgi_listeners[i];
			if (epoll_ctl(uasgi.epfd, enable ? EPOLL_CTL_ADD : EPOLL_CTL_DEL, asgi_listeners[i].uwsgi_sock->fd, &ee)) {
				uwsgi_error("asgi_listen()/epoll_ctl()");
			}
			continue;
		}
#endif
		PyObject *fd = PyLong_FromLong(asgi_listeners[i].uwsgi_sock->fd);
		if (!fd) {
			PyErr_Clear();
			continue;
		}
		if (enable) {
			asgi_loop_call(uasgi.add_reader, fd, asgi_listeners[i].cb);
		}
		else {
			asgi_loop_call(uasgi.remove_reader, fd, NULL);
		}
		Py_DECREF(fd);
	}
}

void asgi_accept_resume() {
	if (!uasgi.accept_paused)
		return;
	uasgi.accept_paused = 0;
	asgi_listen(1);
}

void asgi_accept(struct uwsgi_socket *uwsgi_sock) {
	int i;

	// take what is waiting, but let the other events have their turn
	for (i = 0; i < 64; i++) {
		struct wsgi_request *wsgi_req = find_first_available_wsgi_req();
		if (!wsgi_req) {
			// every core holds a connection: leave the others in the backlog
			uwsgi_async_queue_is_full(uwsgi_now());
			uasgi.accept_paused = 1;
			asgi_listen(0);
			return;
		}

		uwsgi.wsgi_req = wsgi_req;
		wsgi_req_setup(wsgi_req, wsgi_req->async_id, uwsgi_sock);
		if (wsgi_req_simple_accept(wsgi_req, uwsgi_sock->fd)) {
			uwsgi.async_queue_unused_ptr++;
			uwsgi.async_queue_unused[uwsgi.async_queue_unused_ptr] = wsgi_req;
			return;
		}

		asgi_conn_setup(&uasgi.conns[wsgi_req->async_id], wsgi_req);
	}
}

#ifdef __linux__
/*
	The engine's own epoll set is one descriptor for the event loop: when it
	is readable, the events of all the connections are taken here in one go.
*/
void asgi_poll() {
	struct epoll_event events[256];
	int i;

	int n = epoll_wait(uasgi.epfd, events, 256, 0);
	for (i = 0; i < n; i++) {
		void *ptr = events[i].data.ptr;
		uint32_t ev = events[i].events;

		if (ptr >= (void *) asgi_listeners && ptr < (void *) (asgi_listeners + ASGI_MAX_LISTENERS)) {
			if (!uasgi.accept_paused && !uasgi.stopping) {
				asgi_accept(((struct asgi_listener *) ptr)->uwsgi_sock);
			}
			continue;
		}

		// an earlier event of this round may have closed (or reused) the connection:
		// its handlers then find nothing to read or to write
		struct asgi_conn *c = (struct asgi_conn *) ptr;
		if (c->state == ASGI_FREE)
			continue;
		if ((ev & EPOLLOUT) && c->writing) {
			asgi_conn_on_writable(c);
		}
		if (c->state == ASGI_FREE)
			continue;
		if (ev & EPOLLIN) {
			if (c->reading)
				asgi_conn_on_readable(c);
		}
		else if (ev & (EPOLLERR | EPOLLHUP)) {
			// nothing to read and the connection is broken: do not let it spin the loop
			asgi_conn_hangup(c);
		}
	}
}
#else
void asgi_poll() {
}
#endif

static void asgi_sweep_schedule() {
	PyObject *delay = PyLong_FromLong(1);
	asgi_loop_call(uasgi.call_later, delay, uasgi.sweep_cb);
	Py_XDECREF(delay);
}

// once a second: drop the connections that wait too long for a request
// how far uWSGI's clock is from Unix time, when it is another clock (kept current by the sweep)
void asgi_clock_sync() {
	if (!uasgi.clock_not_unix)
		return;
	struct timeval tv;
	gettimeofday(&tv, NULL);
	uasgi.clock_offset = (int64_t) tv.tv_sec * 1000000 + tv.tv_usec - (int64_t) uwsgi_micros();
}

void asgi_sweep() {
	int i;
	time_t now = uwsgi_now();

	asgi_clock_sync();

	for (i = 0; i < uasgi.nconns; i++) {
		struct asgi_conn *c = &uasgi.conns[i];
		if (c->state == ASGI_HEAD && c->deadline && now > c->deadline) {
			asgi_conn_drop(c);
		}
		else if (c->state == ASGI_ACTIVE && c->writing && c->write_deadline && now > c->write_deadline) {
			uwsgi_log("[asgi] %.*s has not read any of its response for %d seconds: closing the connection\n", c->wsgi_req->remote_addr_len, c->wsgi_req->remote_addr, uasgi.write_timeout);
			c->disconnected = 1;
			c->wsgi_req->write_errors++;
			asgi_request_finish(c, 1);
		}
		else if (c->state == ASGI_ACTIVE && c->ws) {
			asgi_ws_tick(c, now);
		}
	}
	asgi_sweep_schedule();
}

void asgi_check_stopped() {
	if (uasgi.stopping && uasgi.busy <= 0) {
		PyObject *ret = PyObject_CallMethod(uasgi.serving, "stop", NULL);
		if (!ret) {
			asgi_print_exception("stopping the loop");
			return;
		}
		Py_DECREF(ret);
	}
}

/*
	Stop the worker: no new connections, the requests being served run to
	their end, then the loop stops. Asked twice, it does not wait.
*/
void asgi_stop(int exit_code) {
	int i;

	if (uasgi.stopping) {
		uasgi.busy = 0;
		asgi_check_stopped();
		return;
	}

	uasgi.stopping = 1;
	uasgi.exit_code = exit_code;
	uwsgi.workers[uwsgi.mywid].manage_next_request = 0;

	if (!uasgi.accept_paused) {
		asgi_listen(0);
	}
	if (uwsgi.workers[uwsgi.mywid].shutdown_sockets) {
		uwsgi_shutdown_all_sockets();
	}

	for (i = 0; i < uasgi.nconns; i++) {
		struct asgi_conn *c = &uasgi.conns[i];
		if (c->state == ASGI_ACTIVE && c->ws) {
			// a websocket would keep the worker forever: tell the client to come back
			asgi_ws_going_away(c);
		}
		else {
			asgi_conn_drop(c);
		}
	}

	asgi_check_stopped();
}

// max-requests and friends
static void asgi_gbcw() {
	if (!uasgi.stopping) {
		uwsgi_log("...The work of process %d is done. Seeya!\n", getpid());
	}
	asgi_stop(UWSGI_RELOAD_CODE);
}

static void asgi_on_signal(int signum, int exit_code) {
	PyObject *cb = asgi_callable_new(ASGI_CB_STOP, NULL);
	if (!cb)
		uwsgi_pyexit;
	((struct asgi_callable *) cb)->arg = exit_code;
	PyObject *ret = PyObject_CallMethod(uasgi.loop, "add_signal_handler", "iO", signum, cb);
	if (!ret)
		uwsgi_pyexit;
	Py_DECREF(ret);
	Py_DECREF(cb);
}

static void asgi_on_uwsgi_signal(int fd) {
	PyObject *cb = asgi_callable_new(ASGI_CB_SIGNAL, NULL);
	if (!cb)
		uwsgi_pyexit;
	((struct asgi_callable *) cb)->arg = fd;
	PyObject *ret = PyObject_CallMethod(uasgi.loop, "add_reader", "iO", fd, cb);
	if (!ret)
		uwsgi_pyexit;
	Py_DECREF(ret);
	Py_DECREF(cb);
}

static PyObject *asgi_new_loop(PyObject *asyncio) {
	PyObject *loop = NULL;
	int want_uvloop = !uasgi.loop_name || !strcmp(uasgi.loop_name, "auto") || !strcmp(uasgi.loop_name, "uvloop");

	if (uasgi.loop_name && !want_uvloop && strcmp(uasgi.loop_name, "asyncio")) {
		uwsgi_log("[asgi] unknown event loop \"%s\"\n", uasgi.loop_name);
		exit(1);
	}

	if (want_uvloop) {
		PyObject *uvloop = PyImport_ImportModule("uvloop");
		if (uvloop) {
			loop = PyObject_CallMethod(uvloop, "new_event_loop", NULL);
			if (!loop)
				uwsgi_pyexit;
			if (uwsgi.mywid == 1)
				uwsgi_log("[asgi] using the uvloop event loop\n");
		}
		else if (uasgi.loop_name && !strcmp(uasgi.loop_name, "uvloop")) {
			uwsgi_pyexit;
		}
		else {
			PyErr_Clear();
		}
	}

	if (!loop) {
		loop = PyObject_CallMethod(asyncio, "new_event_loop", NULL);
		if (!loop)
			uwsgi_pyexit;
		if (uwsgi.mywid == 1)
			uwsgi_log("[asgi] using the asyncio event loop\n");
	}

	PyObject *ret = PyObject_CallMethod(asyncio, "set_event_loop", "O", loop);
	if (!ret)
		uwsgi_pyexit;
	Py_DECREF(ret);
	return loop;
}

static PyObject *asgi_attr(PyObject *ob, char *name) {
	PyObject *attr = PyObject_GetAttrString(ob, name);
	if (!attr)
		uwsgi_pyexit;
	return attr;
}

static PyObject *asgi_intern(char *value) {
	PyObject *s = PyUnicode_InternFromString(value);
	if (!s)
		uwsgi_pyexit;
	return s;
}

/*
	uwsgi.current_wsgi_req: the request of the running task, so that
	uwsgi.* functions called by the application (uwsgi.set_logvar(),
	uwsgi.get_logvar()...) act on its own request, not on whichever the
	engine touched last. Outside a request (lifespan, loop callbacks) it is
	uwsgi.wsgi_req, as with the default; for a request that is over (a task
	that outlived its response) there is none: its core may be serving
	another request already.
*/
static struct wsgi_request *asgi_current_wsgi_req(void) {
	PyObject *value = NULL;
	uint64_t gen = 0;

	// another thread (without the GIL) cannot look at Python
	if (!uasgi.request_var || !PyGILState_Check())
		return uwsgi.wsgi_req;
	if (PyContextVar_Get(uasgi.request_var, NULL, &value)) {
		PyErr_Clear();
		return uwsgi.wsgi_req;
	}
	struct asgi_conn *c = asgi_callable_conn(value, &gen);
	Py_XDECREF(value);
	if (!c)
		return uwsgi.wsgi_req;
	if (c->gen != gen || c->state != ASGI_ACTIVE)
		return NULL;
	return c->wsgi_req;
}

static void asgi_loop() {
	int i;

	if (!uasgi.app) {
		uwsgi_log("the asgi loop engine requires an application (--asgi <module:callable>)\n");
		exit(1);
	}

	// get the GIL: the loop holds it, and gives it up only while it waits for events
	UWSGI_GET_GIL

	up.gil_get = asgi_gil_get;
	up.gil_release = asgi_gil_release;

	uwsgi.wait_write_hook = asgi_wait_hook;
	uwsgi.wait_read_hook = asgi_wait_hook;
	uwsgi.gbcw_hook = asgi_gbcw;

	if (uasgi.app_id < 0 || !uasgi.callable) {
		uwsgi_log("[asgi] no application loaded\n");
		exit(UWSGI_FAILED_APP_CODE);
	}

	if (uasgi.keepalive_timeout <= 0) {
		uasgi.keepalive_timeout = 5;
	}

	if (asgi_types_init())
		uwsgi_pyexit;

	PyObject *asyncio = PyImport_ImportModule("asyncio");
	if (!asyncio)
		uwsgi_pyexit;

	uasgi.loop = asgi_new_loop(asyncio);
	uasgi.add_reader = asgi_attr(uasgi.loop, "add_reader");
	uasgi.remove_reader = asgi_attr(uasgi.loop, "remove_reader");
	uasgi.add_writer = asgi_attr(uasgi.loop, "add_writer");
	uasgi.remove_writer = asgi_attr(uasgi.loop, "remove_writer");
	uasgi.create_future = asgi_attr(uasgi.loop, "create_future");
	uasgi.create_task = asgi_attr(uasgi.loop, "create_task");
	uasgi.call_later = asgi_attr(uasgi.loop, "call_later");
	uasgi.call_soon = asgi_attr(uasgi.loop, "call_soon");
	uasgi.request_var = PyContextVar_New("uwsgi.asgi.request", NULL);
	if (!uasgi.request_var)
		uwsgi_pyexit;
	// after the application is imported: what its modules set is in every request (see asgi_request_context_enter)
	uasgi.base_ctx = PyContext_CopyCurrent();
	if (!uasgi.base_ctx)
		uwsgi_pyexit;
	uasgi.task_type = asgi_attr(asyncio, "Task");

#if PY_VERSION_HEX >= 0x030c0000
	// Task(coro, loop=loop, eager_start=True, context=ctx)
	if (!uasgi.no_eager) {
		uasgi.task_kwnames = Py_BuildValue("(sss)", "loop", "eager_start", "context");
		if (!uasgi.task_kwnames)
			uwsgi_pyexit;
	}
#endif
	// loop.create_task(coro, context=ctx)
	uasgi.create_task_kwnames = Py_BuildValue("(s)", "context");
	if (!uasgi.create_task_kwnames)
		uwsgi_pyexit;

	uasgi.tasks = PySet_New(NULL);
	uasgi.empty_bytes = PyBytes_FromStringAndSize("", 0);
	uasgi.empty_str = PyUnicode_FromString("");
	uasgi.asgi_info = Py_BuildValue("{s:s,s:s}", "version", "3.0", "spec_version", "2.3");
	if (!uasgi.tasks || !uasgi.empty_bytes || !uasgi.empty_str || !uasgi.asgi_info)
		uwsgi_pyexit;

	uasgi.s_type = asgi_intern("type");
	uasgi.s_asgi = asgi_intern("asgi");
	uasgi.s_http_version = asgi_intern("http_version");
	uasgi.s_method = asgi_intern("method");
	uasgi.s_scheme = asgi_intern("scheme");
	uasgi.s_path = asgi_intern("path");
	uasgi.s_raw_path = asgi_intern("raw_path");
	uasgi.s_query_string = asgi_intern("query_string");
	uasgi.s_root_path = asgi_intern("root_path");
	uasgi.s_headers = asgi_intern("headers");
	uasgi.s_client = asgi_intern("client");
	uasgi.s_server = asgi_intern("server");
	uasgi.s_state = asgi_intern("state");
	uasgi.s_status = asgi_intern("status");
	uasgi.s_body = asgi_intern("body");
	uasgi.s_more_body = asgi_intern("more_body");
	uasgi.s_http = asgi_intern("http");
	uasgi.s_https = asgi_intern("https");
	uasgi.s_http_request = asgi_intern("http.request");
	uasgi.s_http_disconnect = asgi_intern("http.disconnect");
	uasgi.s_1_1 = asgi_intern("1.1");
	uasgi.s_1_0 = asgi_intern("1.0");
	uasgi.s_get = asgi_intern("GET");
	uasgi.s_post = asgi_intern("POST");
	uasgi.s_done = asgi_intern("done");
	uasgi.s_cancelled = asgi_intern("cancelled");
	uasgi.s_exception = asgi_intern("exception");
	uasgi.s_set_result = asgi_intern("set_result");
	uasgi.s_add_done_callback = asgi_intern("add_done_callback");
	uasgi.s_websocket = asgi_intern("websocket");
	uasgi.s_ws = asgi_intern("ws");
	uasgi.s_wss = asgi_intern("wss");
	uasgi.s_websocket_connect = asgi_intern("websocket.connect");
	uasgi.s_websocket_receive = asgi_intern("websocket.receive");
	uasgi.s_websocket_disconnect = asgi_intern("websocket.disconnect");
	uasgi.s_text = asgi_intern("text");
	uasgi.s_bytes = asgi_intern("bytes");
	uasgi.s_code = asgi_intern("code");
	uasgi.s_reason = asgi_intern("reason");
	uasgi.s_subprotocol = asgi_intern("subprotocol");
	uasgi.s_subprotocols = asgi_intern("subprotocols");
	uasgi.s_extensions = asgi_intern("extensions");
	uasgi.s_uasgi = asgi_intern("uasgi");
	uasgi.s_start_time = asgi_intern("start_time");
	uasgi.s_websocket_http_response = asgi_intern("websocket.http.response");
	uasgi.s_http_response_pathsend = asgi_intern("http.response.pathsend");

	// the default clock (unix) and realtime are Unix time already
	uasgi.clock_not_unix = strcmp(uwsgi.clock->name, "unix") && strcmp(uwsgi.clock->name, "realtime");
	asgi_clock_sync();

	// llhttp parses the requests of HTTP sockets
	asgi_http_parser_init();

	uasgi.nconns = uwsgi.async;
	uasgi.conns = uwsgi_calloc(sizeof(struct asgi_conn) * uasgi.nconns);
	for (i = 0; i < uasgi.nconns; i++) {
		struct asgi_conn *c = &uasgi.conns[i];
		c->id = i;
		c->fd = -1;
		c->file_fd = -1;
		c->read_cb = asgi_callable_new(ASGI_CB_READ, c);
		c->write_cb = asgi_callable_new(ASGI_CB_WRITE, c);
		if (!c->read_cb || !c->write_cb)
			uwsgi_pyexit;
	}

#ifdef __linux__
	if (!uasgi.loop_poll) {
		uasgi.epfd = epoll_create1(EPOLL_CLOEXEC);
		if (uasgi.epfd < 0) {
			uwsgi_error("epoll_create1()");
			exit(1);
		}
		PyObject *poll_cb = asgi_callable_new(ASGI_CB_POLL, NULL);
		if (!poll_cb)
			uwsgi_pyexit;
		PyObject *poll_ret = PyObject_CallMethod(uasgi.loop, "add_reader", "iO", uasgi.epfd, poll_cb);
		if (!poll_ret)
			uwsgi_pyexit;
		Py_DECREF(poll_ret);
		Py_DECREF(poll_cb);
	}
#endif

	asgi_proxy_init();

	// the application starts before the first connection is taken
	if (asgi_lifespan_startup()) {
		asgi_print_exception("lifespan startup");
		exit(UWSGI_FAILED_APP_CODE);
	}

	struct uwsgi_socket *uwsgi_sock = uwsgi.sockets;
	while (uwsgi_sock) {
		if (uwsgi_sock->fd > -1) {
			if (uwsgi_sock->proto_write != uwsgi_proto_base_write) {
				uwsgi_log("[asgi] the %s protocol of socket %s is not supported, skipping it\n", uwsgi_sock->proto_name ? uwsgi_sock->proto_name : "uwsgi", uwsgi_sock->name);
			}
			else if (asgi_listeners_cnt < ASGI_MAX_LISTENERS) {
				PyObject *cb = asgi_callable_new(ASGI_CB_ACCEPT, NULL);
				if (!cb)
					uwsgi_pyexit;
				((struct asgi_callable *) cb)->ptr = uwsgi_sock;
				// responses are written in small pieces (headers, chunks): do not let
				// Nagle's algorithm hold them back until the client's delayed ACK.
				// Accepted connections inherit the option.
				if (uwsgi_sock->family == AF_INET
#ifdef AF_INET6
					|| uwsgi_sock->family == AF_INET6
#endif
					) {
					uwsgi_tcp_nodelay(uwsgi_sock->fd);
				}
				// uWSGI's own responses (static files...) are written by the engine
				asgi_conn_hook_socket(uwsgi_sock);
				asgi_listeners[asgi_listeners_cnt].uwsgi_sock = uwsgi_sock;
				asgi_listeners[asgi_listeners_cnt].cb = cb;
				asgi_listeners_cnt++;
			}
			else {
				uwsgi_log("[asgi] more than %d sockets: socket %s is not served, skipping it\n", ASGI_MAX_LISTENERS, uwsgi_sock->name);
			}
		}
		uwsgi_sock = uwsgi_sock->next;
	}
	asgi_listen(1);

	if (uwsgi.signal_socket > -1) {
		asgi_on_uwsgi_signal(uwsgi.signal_socket);
		asgi_on_uwsgi_signal(uwsgi.my_signal_socket);
	}

	/*
		asyncio expects SIGPIPE to be ignored, as Python does by default: a
		broken connection is an EPIPE error. uWSGI's handler (warn_pipe)
		would also call current_wsgi_req() from a signal handler, which
		must not touch Python (asgi_current_wsgi_req).
	*/
	signal(SIGPIPE, SIG_IGN);
	uwsgi.current_wsgi_req = asgi_current_wsgi_req;

	// the loop replaces the worker's signal handlers: requests in flight are not cut
	asgi_on_signal(SIGHUP, UWSGI_RELOAD_CODE);
	asgi_on_signal(SIGINT, UWSGI_END_CODE);
	asgi_on_signal(SIGTERM, UWSGI_END_CODE);

	uasgi.sweep_cb = asgi_callable_new(ASGI_CB_SWEEP, NULL);
	if (!uasgi.sweep_cb)
		uwsgi_pyexit;
	uasgi.flush_cb = asgi_callable_new(ASGI_CB_FLUSH, NULL);
	if (!uasgi.flush_cb)
		uwsgi_pyexit;
	asgi_sweep_schedule();

	// serve until asgi_check_stopped(), with a main task like asyncio.run() has (see lifespan.c)
	PyObject *main = PyObject_CallMethod(uasgi.serving, "main", NULL);
	PyObject *ret = main ? PyObject_CallMethod(uasgi.loop, "run_until_complete", "O", main) : NULL;
	Py_XDECREF(main);
	if (!ret) {
		asgi_print_exception("event loop");
	}
	Py_XDECREF(ret);

	asgi_lifespan_shutdown();
	asgi_loop_close();

	exit(uasgi.exit_code ? uasgi.exit_code : UWSGI_END_CODE);
}

static void asgi_init_apps() {
	if (!uasgi.app)
		return;

	// same GIL dance as the python plugin's init_apps
	if (uwsgi.mywid > 0 || up.call_uwsgi_fork_hooks) {
		UWSGI_GET_GIL;
	}

	uasgi.app_id = init_uwsgi_app(LOADER_UWSGI, uasgi.app, uwsgi.wsgi_req, up.main_thread, PYTHON_APP_TYPE_ASGI);
	if (uasgi.app_id >= 0) {
		uasgi.callable = uwsgi_apps[uasgi.app_id].callable;
	}

	if (uwsgi.mywid > 0 || up.call_uwsgi_fork_hooks) {
		UWSGI_RELEASE_GIL;
	}
}

static void asgi_on_load() {
	uasgi.app_id = -1;
	uasgi.epfd = -1;
	// options are parsed after on_load
	uasgi.write_timeout = 60;
	uwsgi_register_loop((char *) "asgi", asgi_loop);
}

struct uwsgi_plugin asgi_plugin = {
	.name = "asgi",
	.options = asgi_options,
	.on_load = asgi_on_load,
	.init_apps = asgi_init_apps,
};
