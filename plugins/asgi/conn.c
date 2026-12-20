#include "asgi.h"

/*

	Connection I/O: everything here runs inside an event loop callback and
	never waits. Reads feed the request parser or the request body. Writes
	go to the socket at once (asgi_conn_writev) and only what the socket
	refuses is queued, or are batched (asgi_conn_write): see asgi_conn_write.

*/

// shared by all the connections: a callback never keeps data in it
static char asgi_scratch[65536];

#ifndef MSG_MORE
#define MSG_MORE 0
#endif

int asgi_buf_append(struct asgi_buf *ab, const char *data, size_t n) {
	if (!n)
		return 0;
	if (ab->len + n > ab->cap) {
		// reclaim the consumed part before growing
		if (ab->pos > 0) {
			memmove(ab->buf, ab->buf + ab->pos, ab->len - ab->pos);
			ab->len -= ab->pos;
			ab->pos = 0;
		}
		if (ab->len + n > ab->cap) {
			size_t cap = ab->cap ? ab->cap : 4096;
			while (cap < ab->len + n)
				cap *= 2;
			char *tmp = realloc(ab->buf, cap);
			if (!tmp) {
				uwsgi_error("asgi_buf_append()/realloc()");
				exit(1);
			}
			ab->buf = tmp;
			ab->cap = cap;
		}
	}
	memcpy(ab->buf + ab->len, data, n);
	ab->len += n;
	return 0;
}

// room for n more bytes at the end: the caller fills it and adds n to len
static char *asgi_buf_reserve(struct asgi_buf *ab, size_t n) {
	if (ab->len + n > ab->cap) {
		if (ab->pos > 0) {
			memmove(ab->buf, ab->buf + ab->pos, ab->len - ab->pos);
			ab->len -= ab->pos;
			ab->pos = 0;
		}
		if (ab->len + n > ab->cap) {
			size_t cap = ab->cap ? ab->cap : 4096;
			while (cap < ab->len + n)
				cap *= 2;
			char *tmp = realloc(ab->buf, cap);
			if (!tmp) {
				uwsgi_error("asgi_buf_reserve()/realloc()");
				exit(1);
			}
			ab->buf = tmp;
			ab->cap = cap;
		}
	}
	return ab->buf + ab->len;
}

int asgi_buf_prepend(struct asgi_buf *ab, const char *data, size_t n) {
	if (!n)
		return 0;
	if (ab->pos >= n) {
		ab->pos -= n;
		memcpy(ab->buf + ab->pos, data, n);
		return 0;
	}
	size_t cur = ab->len - ab->pos;
	if (cur + n > ab->cap) {
		size_t cap = ab->cap ? ab->cap : 4096;
		while (cap < cur + n)
			cap *= 2;
		char *tmp = realloc(ab->buf, cap);
		if (!tmp) {
			uwsgi_error("asgi_buf_prepend()/realloc()");
			exit(1);
		}
		ab->buf = tmp;
		ab->cap = cap;
	}
	memmove(ab->buf + n, ab->buf + ab->pos, cur);
	memcpy(ab->buf, data, n);
	ab->pos = 0;
	ab->len = cur + n;
	return 0;
}

void asgi_buf_reset(struct asgi_buf *ab) {
	ab->pos = 0;
	ab->len = 0;
	// do not let one big request pin memory on an idle connection
	if (ab->cap > 256 * 1024) {
		free(ab->buf);
		ab->buf = NULL;
		ab->cap = 0;
	}
}

static void asgi_loop_call(PyObject *method, PyObject *a, PyObject *b) {
	PyObject *ret = PyObject_CallFunctionObjArgs(method, a, b, NULL);
	if (!ret) {
		asgi_print_exception("event loop call");
		return;
	}
	Py_DECREF(ret);
}

static void asgi_loop_fd(PyObject *method, int fd, PyObject *cb) {
	PyObject *py_fd = PyLong_FromLong(fd);
	if (!py_fd) {
		PyErr_Clear();
		return;
	}
	asgi_loop_call(method, py_fd, cb);
	Py_DECREF(py_fd);
}

#ifdef __linux__
// bring the engine's poller in line with what the connection waits for
static void asgi_conn_poll_update(struct asgi_conn *c) {
	uint32_t want = (c->reading ? EPOLLIN : 0) | (c->writing ? EPOLLOUT : 0);
	if (want == c->polled)
		return;
	struct epoll_event ee;
	memset(&ee, 0, sizeof(struct epoll_event));
	ee.events = want;
	ee.data.ptr = c;
	int op = !c->polled ? EPOLL_CTL_ADD : (want ? EPOLL_CTL_MOD : EPOLL_CTL_DEL);
	if (epoll_ctl(uasgi.epfd, op, c->fd, &ee)) {
		uwsgi_error("asgi_conn_poll_update()/epoll_ctl()");
	}
	c->polled = want;
}
#else
static void asgi_conn_poll_update(struct asgi_conn *c) {
}
#endif

void asgi_conn_start_read(struct asgi_conn *c) {
	if (c->reading)
		return;
	c->reading = 1;
	if (uasgi.epfd > -1) {
		asgi_conn_poll_update(c);
		return;
	}
	asgi_loop_fd(uasgi.add_reader, c->fd, c->read_cb);
}

void asgi_conn_stop_read(struct asgi_conn *c) {
	if (!c->reading)
		return;
	c->reading = 0;
	if (uasgi.epfd > -1) {
		asgi_conn_poll_update(c);
		return;
	}
	asgi_loop_fd(uasgi.remove_reader, c->fd, NULL);
}

static void asgi_conn_start_write(struct asgi_conn *c) {
	if (c->writing)
		return;
	c->writing = 1;
	c->write_deadline = uasgi.write_timeout > 0 ? uwsgi_now() + uasgi.write_timeout : 0;
	if (uasgi.epfd > -1) {
		asgi_conn_poll_update(c);
		return;
	}
	asgi_loop_fd(uasgi.add_writer, c->fd, c->write_cb);
}

static void asgi_conn_stop_write(struct asgi_conn *c) {
	if (!c->writing)
		return;
	c->writing = 0;
	c->write_deadline = 0;
	if (uasgi.epfd > -1) {
		asgi_conn_poll_update(c);
		return;
	}
	asgi_loop_fd(uasgi.remove_writer, c->fd, NULL);
}

// the poller reports an error or a hangup on a connection that is not being read
void asgi_conn_hangup(struct asgi_conn *c) {
	if (c->state == ASGI_HEAD) {
		asgi_conn_drop(c);
	}
	else if (c->state == ASGI_ACTIVE) {
		c->disconnected = 1;
		asgi_request_finish(c, 1);
	}
}

// give value to whoever awaits the future in *slot (the future may have been cancelled)
void asgi_future_resolve(PyObject **slot, PyObject *value) {
	PyObject *fut = *slot;
	if (!fut)
		return;
	*slot = NULL;
	PyObject *done = PyObject_CallMethodNoArgs(fut, uasgi.s_done);
	if (done == Py_False) {
		PyObject *ret = PyObject_CallMethodOneArg(fut, uasgi.s_set_result, value);
		Py_XDECREF(ret);
	}
	Py_XDECREF(done);
	if (PyErr_Occurred()) {
		asgi_print_exception("future");
	}
	Py_DECREF(fut);
}

// the engine is done with the file being sent (if any)
static void asgi_conn_file_close(struct asgi_conn *c) {
	if (!c->sending_file)
		return;
	close(c->file_fd);
	c->file_fd = -1;
	c->sending_file = 0;
	c->file_copy = 0;
	c->file_left = 0;
	c->file_tail_len = 0;
}

static void asgi_conn_reset_request(struct asgi_conn *c) {
	asgi_conn_file_close(c);
	c->is_static = 0;
	c->resp_cl = 0;
	c->req_started = 0;
	c->http11 = 0;
	c->keepalive = 0;
	c->expect_continue = 0;
	c->body_chunked = 0;
	c->body_complete = 0;
	c->body_eof_delivered = 0;
	c->body_error = 0;
	c->head_only = 0;
	c->response_started = 0;
	c->head_sent = 0;
	c->response_complete = 0;
	c->chunked_out = 0;
	c->has_content_length = 0;
	c->has_connection = 0;
	c->has_date = 0;
	c->no_body = 0;
	c->disconnected = 0;
	c->req_upgrade = 0;
	c->req_conn_upgrade = 0;
	c->req_ws_v13 = 0;
	c->ws = 0;
	c->ws_connect_delivered = 0;
	c->ws_disconnect_queued = 0;
	c->ws_state = 0;
	c->ws_code = 0;
	c->ws_queued = 0;
	c->ws_deadline = 0;
	c->ws_in_msgs = 0;
	c->ws_in_bytes = 0;
	c->ws_out_msgs = 0;
	c->ws_out_bytes = 0;
	c->body_remaining = 0;
	// the next request head
	if (c->is_http)
		llhttp_reset(&c->parser);
	c->head_parsed = 0;
	c->method = 0;
	c->method_len = 0;
	c->url = 0;
	c->url_len = 0;
	c->nhdrs = 0;
	c->hdr_state = 0;
	c->head_done = 0;
	c->head_status = 0;
	asgi_buf_reset(&c->in);
	asgi_buf_reset(&c->out);
	c->batched = 0;
}

// a connection has just been accepted on wsgi_req
void asgi_conn_setup(struct asgi_conn *c, struct wsgi_request *wsgi_req) {
	c->wsgi_req = wsgi_req;
	c->fd = wsgi_req->fd;
	c->state = ASGI_HEAD;
	c->gen++;
	c->reading = 0;
	c->writing = 0;
	c->polled = 0;
	c->in_process = 0;
	c->is_http = wsgi_req->socket->proto == uwsgi_proto_http_parser;
	c->client_trusted = -1;
	if (c->is_http)
		asgi_http_conn_setup(c);
	asgi_conn_reset_request(c);
	asgi_buf_reset(&c->carry);
	c->deadline = uwsgi_now() + uwsgi.socket_timeout;
	asgi_conn_start_read(c);
}

// the first bytes of a request are here
static void asgi_request_begin(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	wsgi_req->start_of_request = uwsgi_micros();
	wsgi_req->start_of_request_in_sec = wsgi_req->start_of_request / 1000000;
	uwsgi.workers[uwsgi.mywid].cores[c->id].in_request = 1;
	c->req_started = 1;
	c->deadline = uwsgi_now() + uwsgi.socket_timeout;
}

// close the connection and give its core back
static void asgi_conn_release(struct asgi_conn *c) {
	// the poller must forget the descriptor before it is closed
	if (uasgi.epfd > -1) {
		c->reading = 0;
		c->writing = 0;
		asgi_conn_poll_update(c);
	}
	else {
		asgi_conn_stop_read(c);
		asgi_conn_stop_write(c);
	}
	c->write_deadline = 0;
	asgi_conn_file_close(c);
	close(c->fd);
	c->fd = -1;
	c->state = ASGI_FREE;
	c->deadline = 0;
	asgi_buf_reset(&c->in);
	asgi_buf_reset(&c->carry);
	asgi_buf_reset(&c->out);
	c->batched = 0;
	Py_CLEAR(c->client);
	c->client_trusted = -1;
	Py_CLEAR(c->server);

	uwsgi.async_queue_unused_ptr++;
	uwsgi.async_queue_unused[uwsgi.async_queue_unused_ptr] = c->wsgi_req;

	if (uasgi.accept_paused && !uasgi.stopping) {
		asgi_accept_resume();
	}
}

// close a connection that is not serving a request: nothing is logged or accounted
void asgi_conn_drop(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;

	if (c->state != ASGI_HEAD)
		return;

	if (wsgi_req->proto_parser_buf) {
		free(wsgi_req->proto_parser_buf);
	}
	if (wsgi_req->uh) {
		wsgi_req->uh->pktsize = 0;
	}
	memset(wsgi_req, 0, sizeof(struct wsgi_request));
	wsgi_req->async_id = c->id;
	uwsgi.workers[uwsgi.mywid].cores[c->id].in_request = 0;

	asgi_conn_release(c);
}

/*
	The current request is over: its response is complete and written, or
	the connection is lost (abort).

	The request is logged and accounted here. The application task may still
	be running (background work after the response): it is left alone, and
	its receive() and send() become stale.
*/
void asgi_request_finish(struct asgi_conn *c, int abort) {
	struct wsgi_request *wsgi_req = c->wsgi_req;

	if (c->state != ASGI_ACTIVE)
		return;

	// a websocket application learns here how its connection ended
	if (c->ws) {
		asgi_ws_finish(c);
	}

	int keep = !abort && c->keepalive && c->body_complete && !c->disconnected && !wsgi_req->write_errors && asgi_buf_len(&c->out) == 0 && !c->sending_file;

	c->gen++;

	if (c->recv_fut) {
		PyObject *message = asgi_http_disconnect_message();
		if (message) {
			asgi_future_resolve(&c->recv_fut, message);
			Py_DECREF(message);
		}
		else {
			PyErr_Clear();
			Py_CLEAR(c->recv_fut);
		}
	}
	asgi_future_resolve(&c->drain_fut, Py_None);

	struct uwsgi_socket *uwsgi_sock = wsgi_req->socket;
	int c_len = wsgi_req->c_len;
	union address client_addr = wsgi_req->client_addr;

	uwsgi.wsgi_req = wsgi_req;
	// the descriptor belongs to the connection, not to the request
	wsgi_req->fd_closed = 1;
	// headers that never left must not be written (blocking) by uwsgi_close_request()
	wsgi_req->headers_sent = 1;
	uwsgi_close_request(wsgi_req);
	uasgi.busy--;

	// uwsgi_close_request() can ask the worker to stop (max-requests)
	if (!keep || uasgi.stopping) {
		asgi_conn_release(c);
		asgi_check_stopped();
		return;
	}

	// same connection, next request
	wsgi_req_setup(wsgi_req, c->id, uwsgi_sock);
	wsgi_req->fd = c->fd;
	wsgi_req->c_len = c_len;
	wsgi_req->client_addr = client_addr;

	c->state = ASGI_HEAD;
	asgi_conn_reset_request(c);
	c->deadline = uwsgi_now() + uasgi.keepalive_timeout;
	asgi_conn_stop_write(c);
	asgi_conn_start_read(c);

	// the next request may already be here
	asgi_conn_process(c);
}

/*
	Feed the bytes read past the previous request to the parser. Only HTTP
	connections are kept alive, so this is always the HTTP parser.
*/
void asgi_conn_process(struct asgi_conn *c) {
	if (c->in_process)
		return;
	c->in_process = 1;

	while (c->state == ASGI_HEAD && asgi_buf_len(&c->carry) > 0) {
		struct wsgi_request *wsgi_req = c->wsgi_req;
		uwsgi.wsgi_req = wsgi_req;

		if (!c->req_started) {
			asgi_request_begin(c);
		}
		if (!wsgi_req->proto_parser_buf) {
			wsgi_req->proto_parser_buf = uwsgi_malloc(uwsgi.buffer_size);
		}
		size_t room = uwsgi.buffer_size - wsgi_req->proto_parser_pos;
		size_t n = UMIN(room, asgi_buf_len(&c->carry));
		memcpy(wsgi_req->proto_parser_buf + wsgi_req->proto_parser_pos, c->carry.buf + c->carry.pos, n);
		asgi_buf_consume(&c->carry, n);

		// a full buffer without a complete head is refused (431) by the parser
		int ret = asgi_http_head_feed(c, n);
		if (ret == UWSGI_AGAIN)
			continue;
		if (ret != UWSGI_OK) {
			asgi_conn_drop(c);
			break;
		}
		asgi_http_dispatch(c);
	}

	c->in_process = 0;
}

static void asgi_conn_head_readable(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	uwsgi.wsgi_req = wsgi_req;

	if (!c->req_started) {
		asgi_request_begin(c);
	}

	int ret;
	if (c->is_http) {
		// llhttp: the head is read into proto_parser_buf, where its parts stay
		if (!wsgi_req->proto_parser_buf) {
			wsgi_req->proto_parser_buf = uwsgi_malloc(uwsgi.buffer_size);
		}
		ssize_t len = read(c->fd, wsgi_req->proto_parser_buf + wsgi_req->proto_parser_pos, uwsgi.buffer_size - wsgi_req->proto_parser_pos);
		if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
			return;
		}
		ret = len > 0 ? asgi_http_head_feed(c, len) : -1;
	}
	else {
		// the protocol parser does its own read()
		ret = wsgi_req->socket->proto(wsgi_req);
	}
	if (ret == UWSGI_AGAIN) {
		return;
	}
	if (ret != UWSGI_OK) {
		asgi_conn_drop(c);
		return;
	}

	c->in_process = 1;
	asgi_http_dispatch(c);
	c->in_process = 0;

	// the request may already be over, and more of them may be waiting
	asgi_conn_process(c);
}

static void asgi_conn_active_readable(struct asgi_conn *c) {
	size_t want = sizeof(asgi_scratch);

	if (c->ws && c->ws_state != ASGI_WS_CONNECTING) {
		// frames: take whatever is there
	}
	else if (c->body_complete) {
		// only the next request (pipelining) or the end of the connection can come
		size_t held = asgi_buf_len(&c->carry);
		if (held >= uwsgi.buffer_size) {
			asgi_conn_stop_read(c);
			return;
		}
		want = UMIN(want, uwsgi.buffer_size - held);
	}
	else if (!c->is_http) {
		// uwsgi sockets: no more than the body (HTTP sockets: llhttp stops at its end, the rest is kept)
		want = UMIN(want, c->body_remaining);
	}

	ssize_t len = read(c->fd, asgi_scratch, want);
	if (len > 0) {
		if (c->ws) {
			asgi_ws_input(c, asgi_scratch, len);
		}
		else {
			asgi_http_input(c, asgi_scratch, len);
		}
		return;
	}
	if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
		return;
	}

	// the client is gone
	c->disconnected = 1;
	asgi_request_finish(c, 1);
}

void asgi_conn_on_readable(struct asgi_conn *c) {
	if (c->state == ASGI_HEAD) {
		asgi_conn_head_readable(c);
	}
	else if (c->state == ASGI_ACTIVE) {
		asgi_conn_active_readable(c);
	}
}

// the socket took some of the response: the write timeout starts again
static inline void asgi_conn_progress(struct asgi_conn *c) {
	if (c->write_deadline)
		c->write_deadline = uwsgi_now() + uasgi.write_timeout;
}

static int asgi_conn_file_pump(struct asgi_conn *);

void asgi_conn_on_writable(struct asgi_conn *c) {
	if (c->state != ASGI_ACTIVE) {
		asgi_conn_stop_write(c);
		return;
	}

	for (;;) {
		size_t remains = asgi_buf_len(&c->out);
		while (remains > 0) {
			ssize_t len = send(c->fd, c->out.buf + c->out.pos, remains, MSG_NOSIGNAL | (c->sending_file ? MSG_MORE : 0));
			if (len > 0) {
				asgi_buf_consume(&c->out, len);
				remains -= len;
				asgi_conn_progress(c);
				continue;
			}
			if (len < 0 && errno == EINTR)
				continue;
			if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				return;
			c->disconnected = 1;
			c->wsgi_req->write_errors++;
			asgi_request_finish(c, 1);
			return;
		}
		asgi_buf_reset(&c->out);

		// then the file, and what follows it
		if (!c->sending_file)
			break;
		if (asgi_conn_file_pump(c)) {
			asgi_request_finish(c, 1);
			return;
		}
		// the socket is full again
		if (c->sending_file)
			return;
	}

	asgi_conn_stop_write(c);

	if (c->response_complete) {
		asgi_request_finish(c, 0);
		return;
	}
	asgi_future_resolve(&c->drain_fut, Py_None);
}

/*
	Write to the client, or queue what the socket does not take. Batched
	bytes waiting in the output buffer go first, in the same system call.
	Returns -1 when the connection is lost.
*/
int asgi_conn_writev(struct asgi_conn *c, struct iovec *iov, int cnt) {
	struct iovec all[8];
	int i, n = 0;
	size_t total = 0, pending, skip;
	ssize_t written;

	if (c->disconnected)
		return -1;

	// the socket is full: everything waits behind what it has not taken
	if (c->writing || cnt >= 8) {
		for (i = 0; i < cnt; i++) {
			asgi_buf_append(&c->out, iov[i].iov_base, iov[i].iov_len);
		}
		if (c->writing)
			return 0;
		cnt = 0;
	}

	pending = asgi_buf_len(&c->out);
	c->batched = 0;
	if (pending) {
		all[n].iov_base = c->out.buf + c->out.pos;
		all[n].iov_len = pending;
		total += pending;
		n++;
	}
	for (i = 0; i < cnt; i++) {
		if (!iov[i].iov_len)
			continue;
		all[n++] = iov[i];
		total += iov[i].iov_len;
	}
	if (!total)
		return 0;

	do {
		if (n == 1) {
			written = send(c->fd, all[0].iov_base, all[0].iov_len, MSG_NOSIGNAL | (c->sending_file ? MSG_MORE : 0));
		}
		else {
			struct msghdr msg;
			memset(&msg, 0, sizeof(struct msghdr));
			msg.msg_iov = all;
			msg.msg_iovlen = n;
			written = sendmsg(c->fd, &msg, MSG_NOSIGNAL | (c->sending_file ? MSG_MORE : 0));
		}
	} while (written < 0 && errno == EINTR);

	if (written < 0) {
		if (errno != EAGAIN && errno != EWOULDBLOCK) {
			c->disconnected = 1;
			c->wsgi_req->write_errors++;
			return -1;
		}
		written = 0;
	}

	// what was batched leaves the buffer first
	skip = written;
	if (pending) {
		size_t used = UMIN(skip, pending);
		asgi_buf_consume(&c->out, used);
		skip -= used;
	}
	if ((size_t) written == total)
		return 0;

	// queue the rest
	for (i = 0; i < cnt; i++) {
		if (skip >= iov[i].iov_len) {
			skip -= iov[i].iov_len;
			continue;
		}
		asgi_buf_append(&c->out, ((char *) iov[i].iov_base) + skip, iov[i].iov_len - skip);
		skip = 0;
	}
	asgi_conn_start_write(c);
	return 0;
}

/*
	A write that can wait: the bytes are kept in the output buffer and go
	out with the ones that follow, in one system call, when

	- the application is about to wait in receive() (asgi_conn_flush),
	- its turn of the event loop is over (asgi_flush_all, through call_soon),
	- a write that cannot wait comes (asgi_conn_writev),
	- or the batch is big enough.

	The flush on receive() covers request/response exchanges at no cost in
	latency; the flush at the end of the turn covers whatever is sent
	without waiting for the client (streamed responses, pushed messages).

	Returns -1 when the connection is lost.
*/
int asgi_conn_write(struct asgi_conn *c, struct iovec *iov, int cnt) {
	size_t total = 0;
	int i;

	if (uasgi.no_write_batching || c->writing || c->disconnected)
		return asgi_conn_writev(c, iov, cnt);

	for (i = 0; i < cnt; i++) {
		total += iov[i].iov_len;
	}
	// big writes are not copied
	if (total >= ASGI_BATCH_DIRECT || asgi_buf_len(&c->out) + total > ASGI_BATCH_MAX)
		return asgi_conn_writev(c, iov, cnt);

	for (i = 0; i < cnt; i++) {
		asgi_buf_append(&c->out, iov[i].iov_base, iov[i].iov_len);
	}
	if (!c->batched) {
		c->batched = 1;
		if (!c->dirty) {
			c->dirty = 1;
			c->next_dirty = uasgi.dirty;
			uasgi.dirty = c;
		}
		if (!uasgi.flush_scheduled) {
			PyObject *ret = PyObject_CallOneArg(uasgi.call_soon, uasgi.flush_cb);
			if (ret) {
				Py_DECREF(ret);
				uasgi.flush_scheduled = 1;
			}
			else {
				// nothing will come back for it: write now
				asgi_print_exception("call_soon()");
				return asgi_conn_writev(c, NULL, 0);
			}
		}
	}
	return 0;
}

// write what is batched: -1 when the connection is lost (the caller ends the request)
int asgi_conn_flush(struct asgi_conn *c) {
	if (!c->batched)
		return 0;
	return asgi_conn_writev(c, NULL, 0);
}

// the end of the turn: write what every connection has batched
void asgi_flush_all() {
	struct asgi_conn *c = uasgi.dirty;

	uasgi.dirty = NULL;
	uasgi.flush_scheduled = 0;
	while (c) {
		struct asgi_conn *next = c->next_dirty;
		c->dirty = 0;
		c->next_dirty = NULL;
		if (c->state == ASGI_ACTIVE && asgi_conn_flush(c)) {
			asgi_request_finish(c, 1);
		}
		c = next;
	}
}

/*
	Files

	A file is the last part of a response: nothing is written after it but
	its tail (the end of a chunked body), so the output buffer, then the
	file, then the tail go out in this order.

	sendfile() never waits for the socket (it is non-blocking), but it reads
	the file like read() does: a part of it that is not in the page cache is
	read from the disk while the worker waits. Files that are served often
	stay in the page cache.
*/

// send what is left of the file, as far as the socket takes it: -1 when the request must end
static int asgi_conn_file_pump(struct asgi_conn *c) {
	size_t budget = ASGI_FILE_BUDGET;

	while (c->file_left > 0) {
		// the other connections get their turn: the socket is still watched
		if (!budget) {
			asgi_conn_start_write(c);
			return 0;
		}
		size_t want = UMIN(c->file_left, budget);
		ssize_t n;

		if (!c->file_copy) {
#ifdef __linux__
			off_t off = c->file_pos;
			n = sendfile(c->fd, c->file_fd, &off, want);
			if (n < 0 && (errno == EINVAL || errno == ENOSYS)) {
				c->file_copy = 1;
				continue;
			}
#else
			c->file_copy = 1;
			continue;
#endif
		}
		else {
			// through the scratch buffer: what the socket does not take is queued
			n = pread(c->file_fd, asgi_scratch, UMIN(want, sizeof(asgi_scratch)), c->file_pos);
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0) {
				uwsgi_error("asgi_conn_file_pump()/pread()");
				return -1;
			}
			if (n > 0) {
				struct iovec iov;
				iov.iov_base = asgi_scratch;
				iov.iov_len = n;
				if (asgi_conn_writev(c, &iov, 1))
					return -1;
				c->file_pos += n;
				c->file_left -= n;
				budget -= n;
				if (c->writing)
					return 0;
				continue;
			}
		}

		if (n > 0) {
			c->file_pos += n;
			c->file_left -= n;
			budget -= n;
			asgi_conn_progress(c);
			continue;
		}
		if (n == 0) {
			uwsgi_log("[asgi] a file ended before its response: closing the connection\n");
			return -1;
		}
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			asgi_conn_start_write(c);
			return 0;
		}
		c->disconnected = 1;
		c->wsgi_req->write_errors++;
		return -1;
	}

	char tail[sizeof(c->file_tail)];
	size_t tail_len = c->file_tail_len;
	memcpy(tail, c->file_tail, tail_len);
	asgi_conn_file_close(c);
	if (tail_len) {
		struct iovec iov;
		iov.iov_base = tail;
		iov.iov_len = tail_len;
		return asgi_conn_writev(c, &iov, 1);
	}
	return 0;
}

/*
	Send len bytes of the file fd from pos, after what is in the output
	buffer, then tail (at most 8 bytes). The engine closes fd if it owns it;
	otherwise it reads the file at once, or keeps a duplicate of fd.

	Returns -1 when the request must end: the connection is lost, the file is
	shorter than len, or it cannot be read.
*/
int asgi_conn_send_file(struct asgi_conn *c, int fd, int owned, uint64_t pos, uint64_t len, const char *tail, size_t tail_len) {
	if (c->disconnected || c->sending_file || tail_len > sizeof(c->file_tail)) {
		if (owned)
			close(fd);
		return -1;
	}

	// a small file joins the response head in the output buffer
	if (len <= ASGI_FILE_INLINE) {
		char *dst = asgi_buf_reserve(&c->out, len);
		size_t got = 0;
		while (got < len) {
			ssize_t n = pread(fd, dst + got, len - got, pos + got);
			if (n > 0) {
				got += n;
				continue;
			}
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0)
				uwsgi_error("asgi_conn_send_file()/pread()");
			break;
		}
		if (owned)
			close(fd);
		if (got < len) {
			uwsgi_log("[asgi] a file is shorter than its response (or unreadable): closing the connection\n");
			return -1;
		}
		c->out.len += len;
		if (tail_len)
			asgi_buf_append(&c->out, tail, tail_len);
		return asgi_conn_writev(c, NULL, 0);
	}

	if (!owned) {
		fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
		if (fd < 0) {
			uwsgi_error("asgi_conn_send_file()/fcntl()");
			return -1;
		}
	}
#ifdef POSIX_FADV_SEQUENTIAL
	posix_fadvise(fd, pos, len, POSIX_FADV_SEQUENTIAL);
#endif
	c->file_fd = fd;
	c->file_pos = pos;
	c->file_left = len;
	c->file_copy = 0;
	memcpy(c->file_tail, tail, tail_len);
	c->file_tail_len = tail_len;
	c->sending_file = 1;

	// the head goes first (with MSG_MORE: it shares its packet with the file)
	if (c->writing)
		return 0;
	if (asgi_conn_writev(c, NULL, 0))
		return -1;
	if (c->writing)
		return 0;
	return asgi_conn_file_pump(c);
}

/*
	uWSGI's own response writers (static files) write through the
	connection: they never wait for the socket, and what it does
	not take is sent from the event loop. Sockets of the engine never offload
	(an offload thread would take the connection away from it).
*/
static struct asgi_conn *asgi_req_conn(struct wsgi_request *wsgi_req) {
	if (wsgi_req->async_id < 0 || wsgi_req->async_id >= uasgi.nconns)
		return NULL;
	struct asgi_conn *c = &uasgi.conns[wsgi_req->async_id];
	if (c->wsgi_req != wsgi_req || c->state == ASGI_FREE)
		return NULL;
	return c;
}

static int asgi_proto_write(struct wsgi_request *wsgi_req, char *buf, size_t len) {
	struct asgi_conn *c = asgi_req_conn(wsgi_req);
	if (!c)
		return -1;
	struct iovec iov;
	iov.iov_base = buf;
	iov.iov_len = len;
	if (asgi_conn_write(c, &iov, 1))
		return -1;
	wsgi_req->write_pos = len;
	return UWSGI_OK;
}

static int asgi_proto_sendfile(struct wsgi_request *wsgi_req, int fd, size_t pos, size_t len) {
	struct asgi_conn *c = asgi_req_conn(wsgi_req);
	if (!c)
		return -1;
	if (asgi_conn_send_file(c, fd, 0, pos, len, NULL, 0))
		return -1;
	wsgi_req->write_pos = len;
	return UWSGI_OK;
}

void asgi_conn_hook_socket(struct uwsgi_socket *uwsgi_sock) {
	uwsgi_sock->proto_write = asgi_proto_write;
	uwsgi_sock->proto_write_headers = asgi_proto_write;
	// uWSGI falls back to proto_write
	uwsgi_sock->proto_writev = NULL;
	uwsgi_sock->proto_sendfile = asgi_proto_sendfile;
	uwsgi_sock->can_offload = 0;
}
