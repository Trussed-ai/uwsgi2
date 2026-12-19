#include "asgi.h"

/*

	Connection I/O: everything here runs inside an event loop callback and
	never waits. Reads feed the request parser or the request body, writes
	go to the socket at once and only what the socket refuses is queued.

*/

// shared by all the connections: a callback never keeps data in it
static char asgi_scratch[65536];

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

static void asgi_conn_reset_request(struct asgi_conn *c) {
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
	c->body_remaining = 0;
	c->chunk_state = ASGI_CHUNK_SIZE;
	c->chunk_digits = 0;
	c->chunk_remaining = 0;
	asgi_buf_reset(&c->in);
	asgi_buf_reset(&c->out);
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
	close(c->fd);
	c->fd = -1;
	c->state = ASGI_FREE;
	c->deadline = 0;
	asgi_buf_reset(&c->in);
	asgi_buf_reset(&c->carry);
	asgi_buf_reset(&c->out);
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

	int keep = !abort && c->keepalive && c->body_complete && !c->disconnected && !wsgi_req->write_errors && asgi_buf_len(&c->out) == 0;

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
		if (!room) {
			uwsgi_log("invalid HTTP request size (max %u)...skip\n", uwsgi.buffer_size);
			asgi_conn_drop(c);
			break;
		}
		size_t n = UMIN(room, asgi_buf_len(&c->carry));
		memcpy(wsgi_req->proto_parser_buf + wsgi_req->proto_parser_pos, c->carry.buf + c->carry.pos, n);
		asgi_buf_consume(&c->carry, n);

		int ret = uwsgi_proto_http_parser_feed(wsgi_req, n);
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

	// the protocol parser does its own read()
	int ret = wsgi_req->socket->proto(wsgi_req);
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
	else if (!c->body_chunked) {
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

void asgi_conn_on_writable(struct asgi_conn *c) {
	if (c->state != ASGI_ACTIVE) {
		asgi_conn_stop_write(c);
		return;
	}

	size_t remains = asgi_buf_len(&c->out);
	while (remains > 0) {
		ssize_t len = send(c->fd, c->out.buf + c->out.pos, remains, MSG_NOSIGNAL);
		if (len > 0) {
			asgi_buf_consume(&c->out, len);
			remains -= len;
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

	asgi_conn_stop_write(c);
	asgi_buf_reset(&c->out);

	if (c->response_complete) {
		asgi_request_finish(c, 0);
		return;
	}
	asgi_future_resolve(&c->drain_fut, Py_None);
}

/*
	Write to the client, or queue what the socket does not take.
	Returns -1 when the connection is lost.
*/
int asgi_conn_writev(struct asgi_conn *c, struct iovec *iov, int cnt) {
	int i;
	size_t total = 0;
	ssize_t written = 0;

	if (c->disconnected)
		return -1;

	for (i = 0; i < cnt; i++) {
		total += iov[i].iov_len;
	}

	if (asgi_buf_len(&c->out) == 0) {
		if (cnt == 1) {
			written = send(c->fd, iov[0].iov_base, iov[0].iov_len, MSG_NOSIGNAL);
		}
		else {
			struct msghdr msg;
			memset(&msg, 0, sizeof(struct msghdr));
			msg.msg_iov = iov;
			msg.msg_iovlen = cnt;
			written = sendmsg(c->fd, &msg, MSG_NOSIGNAL);
		}
		if (written < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
				c->disconnected = 1;
				c->wsgi_req->write_errors++;
				return -1;
			}
			written = 0;
		}
		if ((size_t) written == total)
			return 0;
	}

	// queue the rest
	size_t skip = written;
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
