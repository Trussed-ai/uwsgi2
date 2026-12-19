#include "asgi.h"

/*

	The WebSocket side of ASGI.

	The handshake request arrives like any HTTP request and is answered
	through the HTTP response code: 101 when the application accepts, an
	ordinary response when it denies (websocket.http.response) or closes.
	After the 101 the connection carries frames, which the codec in
	core/websockets.c turns into events.

	What the application has not taken yet waits in a queue. When the
	connection ends that queue moves to the application's receive(), so the
	core is free at once and the application still reads every message, and
	then how the connection ended.

*/

struct asgi_msg {
	PyObject *message;
	size_t size;
	struct asgi_msg *next;
};

void asgi_ws_free_messages(struct asgi_msg *msg) {
	while (msg) {
		struct asgi_msg *next = msg->next;
		Py_XDECREF(msg->message);
		free(msg);
		msg = next;
	}
}

static PyObject *asgi_ws_disconnect_message(uint16_t code, PyObject *reason) {
	PyObject *message = PyDict_New();
	if (!message)
		return NULL;
	PyObject *py_code = PyLong_FromLong(code);
	if (!py_code || PyDict_SetItem(message, uasgi.s_type, uasgi.s_websocket_disconnect) || PyDict_SetItem(message, uasgi.s_code, py_code) || (reason && PyDict_SetItem(message, uasgi.s_reason, reason))) {
		Py_XDECREF(py_code);
		Py_DECREF(message);
		return NULL;
	}
	Py_DECREF(py_code);
	return message;
}

// hand a message to the application: to the receive() that waits, or to the queue. Steals the reference
static void asgi_ws_push(struct asgi_conn *c, PyObject *message, size_t size) {
	if (!message) {
		asgi_print_exception("websocket message");
		return;
	}
	if (c->recv_fut && !c->ws_head) {
		asgi_future_resolve(&c->recv_fut, message);
		Py_DECREF(message);
		return;
	}
	struct asgi_msg *msg = uwsgi_malloc(sizeof(struct asgi_msg));
	msg->message = message;
	msg->size = size;
	msg->next = NULL;
	if (c->ws_tail)
		c->ws_tail->next = msg;
	else
		c->ws_head = msg;
	c->ws_tail = msg;
	c->ws_queued += size;
}

// the scope items only a websocket has
int asgi_ws_scope(struct asgi_conn *c, PyObject *scope) {
	struct wsgi_request *wsgi_req = c->wsgi_req;

	PyObject *subprotocols = PyList_New(0);
	if (!subprotocols)
		return -1;
	// Sec-WebSocket-Protocol: a, b, c
	char *ptr = wsgi_req->http_sec_websocket_protocol;
	char *end = ptr + wsgi_req->http_sec_websocket_protocol_len;
	while (ptr < end) {
		char *comma = memchr(ptr, ',', end - ptr);
		char *stop = comma ? comma : end;
		char *first = ptr;
		char *last = stop;
		while (first < last && (*first == ' ' || *first == '\t'))
			first++;
		while (last > first && (last[-1] == ' ' || last[-1] == '\t'))
			last--;
		if (last > first) {
			PyObject *name = PyUnicode_DecodeLatin1(first, last - first, NULL);
			if (!name || PyList_Append(subprotocols, name)) {
				Py_XDECREF(name);
				Py_DECREF(subprotocols);
				return -1;
			}
			Py_DECREF(name);
		}
		ptr = stop + 1;
	}
	int ret = PyDict_SetItem(scope, uasgi.s_subprotocols, subprotocols);
	Py_DECREF(subprotocols);
	if (ret)
		return -1;

	// the handshake can be answered with an HTTP response instead of being accepted
	PyObject *extensions = PyDict_GetItemWithError(scope, uasgi.s_extensions);
	if (!extensions) {
		if (!PyErr_Occurred())
			PyErr_SetString(PyExc_RuntimeError, "the scope has no extensions");
		return -1;
	}
	PyObject *empty = PyDict_New();
	if (!empty)
		return -1;
	ret = PyDict_SetItem(extensions, uasgi.s_websocket_http_response, empty);
	Py_DECREF(empty);
	return ret;
}

/*
	Logging. The request line of a websocket is logged when the connection
	ends (uwsgi_close_request), with its whole duration and every byte sent.
	A line for the opening is logged when the handshake is accepted. Both
	carry log variables for --log-format:

		ws_event      open or close
		ws_protocol   the subprotocol chosen by the application
		ws_code       the close code (1006: the connection was lost)
		ws_in         messages received, ws_in_bytes their payload bytes
		ws_out        messages sent, ws_out_bytes their payload bytes
*/
static void asgi_ws_logvar(struct wsgi_request *wsgi_req, char *key, char *val, size_t len) {
	uwsgi_logvar_add(wsgi_req, key, strlen(key), val, UMIN(len, 255));
}

static void asgi_ws_logvar_num(struct wsgi_request *wsgi_req, char *key, unsigned long long n) {
	char buf[24];
	int len = snprintf(buf, sizeof(buf), "%llu", n);
	asgi_ws_logvar(wsgi_req, key, buf, len);
}

static void asgi_ws_log_open(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;

	if (uasgi.no_ws_open_log || !uwsgi.logging_options.enabled || wsgi_req->do_not_log)
		return;

	asgi_ws_logvar(wsgi_req, "ws_event", "open", 4);

	// --log-format, or a request logger of a plugin: the same format
	if (uwsgi.logit != uwsgi_logit_simple) {
		wsgi_req->end_of_request = uwsgi_micros();
		uwsgi.logit(wsgi_req);
		return;
	}

	// the style of uWSGI's own request line
	char when[26];
	char line[4096];
	ctime_r((const time_t *) &wsgi_req->start_of_request_in_sec, when);
	struct uwsgi_logvar *protocol = uwsgi_logvar_get(wsgi_req, "ws_protocol", 11);
	char *remote_user = wsgi_req->remote_user ? wsgi_req->remote_user : "";
	int len = snprintf(line, sizeof(line), "[pid: %d|app: %d|req: -/%llu] %.*s (%.*s) {%d vars in %d bytes} [%.24s] %.*s %.*s => WebSocket opened (%.*s %d)%s%.*s\n", (int) uwsgi.mypid, wsgi_req->app_id, (unsigned long long) uwsgi.workers[0].requests, wsgi_req->remote_addr_len, wsgi_req->remote_addr, wsgi_req->remote_user_len,
		remote_user, wsgi_req->var_cnt, wsgi_req->uh->pktsize, when, wsgi_req->method_len, wsgi_req->method, wsgi_req->uri_len, wsgi_req->uri, wsgi_req->protocol_len, wsgi_req->protocol, wsgi_req->status, protocol ? " subprotocol " : "", protocol ? protocol->vallen : 0, protocol ? protocol->val : "");
	if (len < 0)
		return;
	if ((size_t) len >= sizeof(line)) {
		len = sizeof(line) - 1;
		line[len - 1] = '\n';
	}
	// like uWSGI's request logger: errors are not checked
	if (write(uwsgi.req_log_fd, line, len) < 0) {
	}
}

// the end of an accepted websocket, for its request line
static void asgi_ws_log_close(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	asgi_ws_logvar(wsgi_req, "ws_event", "close", 5);
	asgi_ws_logvar_num(wsgi_req, "ws_code", c->ws_code);
	asgi_ws_logvar_num(wsgi_req, "ws_in", c->ws_in_msgs);
	asgi_ws_logvar_num(wsgi_req, "ws_in_bytes", c->ws_in_bytes);
	asgi_ws_logvar_num(wsgi_req, "ws_out", c->ws_out_msgs);
	asgi_ws_logvar_num(wsgi_req, "ws_out_bytes", c->ws_out_bytes);
}

// the request has been recognized as a websocket handshake: prepare the connection for it
void asgi_ws_begin(struct asgi_conn *c, PyObject *receive) {
	c->ws_state = ASGI_WS_CONNECTING;
	c->ws_code = 1006;
	c->keepalive = 0;
	c->ws_receive = receive;
	Py_XINCREF(receive);
}

// write a frame, or queue what the socket does not take; a batched frame can wait (asgi_conn_write)
static int asgi_ws_frame(struct asgi_conn *c, uint8_t opcode, char *data, size_t len, int batched) {
	char head[10];
	struct iovec iov[2];
	int cnt = 1;

	iov[0].iov_base = head;
	iov[0].iov_len = uwsgi_websocket_frame_head(head, opcode, len);
	if (len > 0) {
		iov[1].iov_base = data;
		iov[1].iov_len = len;
		cnt = 2;
	}
	c->wsgi_req->response_size += iov[0].iov_len + len;
	return batched ? asgi_conn_write(c, iov, cnt) : asgi_conn_writev(c, iov, cnt);
}

static void asgi_ws_send_close(struct asgi_conn *c, uint16_t code, char *reason, size_t reason_len) {
	char frame[127];
	struct iovec iov;
	iov.iov_base = frame;
	iov.iov_len = uwsgi_websocket_close_frame(frame, code, reason, reason_len);
	c->wsgi_req->response_size += iov.iov_len;
	asgi_conn_writev(c, &iov, 1);
}

// the connection is over as soon as what is queued for the client is written
static void asgi_ws_end(struct asgi_conn *c) {
	c->response_complete = 1;
	if (asgi_buf_len(&c->out) == 0) {
		asgi_request_finish(c, 0);
		return;
	}
	// a client that does not read must not keep the connection
	c->ws_state = ASGI_WS_CLOSING;
	c->ws_deadline = uwsgi_now() + ASGI_WS_CLOSE_TIMEOUT;
}

/*
	Close from our side: the close frame goes out and the peer is given some
	time to answer with its own before the connection is dropped.
*/
static void asgi_ws_close(struct asgi_conn *c, uint16_t code, char *reason, size_t reason_len) {
	asgi_ws_send_close(c, code, reason, reason_len);
	c->ws_state = ASGI_WS_CLOSING;
	c->ws_deadline = uwsgi_now() + ASGI_WS_CLOSE_TIMEOUT;
	if (c->disconnected) {
		asgi_request_finish(c, 1);
	}
}

// the peer broke the protocol (or sent what we do not take): tell it why and end the connection
static void asgi_ws_fail(struct asgi_conn *c, uint16_t code) {
	uwsgi_log("[asgi] closing the WebSocket connection of %.*s with status %d\n", c->wsgi_req->remote_addr_len, c->wsgi_req->remote_addr, (int) code);
	if (c->ws_state == ASGI_WS_OPEN) {
		asgi_ws_send_close(c, code, NULL, 0);
		c->ws_code = code;
	}
	asgi_ws_end(c);
}

// bytes from the client
void asgi_ws_input(struct asgi_conn *c, const char *data, size_t len) {
	uint64_t gen = c->gen;

	if (c->ws_state == ASGI_WS_CONNECTING) {
		// frames sent before the handshake is answered wait for it
		asgi_buf_append(&c->carry, data, len);
		return;
	}

	while (len > 0 && c->gen == gen && c->state == ASGI_ACTIVE) {
		struct uwsgi_websocket_event ev;
		size_t used = uwsgi_websocket_decode(c->ws_decoder, (char *) data, len, &ev);
		data += used;
		len -= used;

		switch (ev.type) {
		case UWSGI_WEBSOCKET_TEXT:
		case UWSGI_WEBSOCKET_BINARY:
			// after our own close the application is not listening anymore
			if (c->ws_state != ASGI_WS_OPEN)
				break;
			{
				PyObject *payload;
				if (ev.type == UWSGI_WEBSOCKET_TEXT) {
					// a strict decoder: this is also the UTF-8 validation
					payload = PyUnicode_DecodeUTF8(ev.buf, ev.len, NULL);
					if (!payload) {
						PyErr_Clear();
						asgi_ws_fail(c, 1007);
						return;
					}
				}
				else {
					payload = PyBytes_FromStringAndSize(ev.buf, ev.len);
				}
				PyObject *message = payload ? PyDict_New() : NULL;
				if (message && (PyDict_SetItem(message, uasgi.s_type, uasgi.s_websocket_receive) || PyDict_SetItem(message, ev.type == UWSGI_WEBSOCKET_TEXT ? uasgi.s_text : uasgi.s_bytes, payload))) {
					Py_CLEAR(message);
				}
				Py_XDECREF(payload);
				c->ws_in_msgs++;
				c->ws_in_bytes += ev.len;
				asgi_ws_push(c, message, ev.len);
			}
			break;
		case UWSGI_WEBSOCKET_PING:
			if (c->ws_state == ASGI_WS_OPEN) {
				asgi_ws_frame(c, UWSGI_WEBSOCKET_PONG, ev.buf, ev.len, 0);
			}
			break;
		case UWSGI_WEBSOCKET_PONG:
			c->ws_last_pong = uwsgi_now();
			break;
		case UWSGI_WEBSOCKET_CLOSE:
			if (c->ws_state == ASGI_WS_OPEN) {
				// the peer closes: answer with its status, the application gets it too
				c->ws_code = ev.code;
				if (ev.len > 0) {
					Py_XDECREF(c->ws_reason);
					c->ws_reason = PyUnicode_DecodeUTF8(ev.buf, ev.len, "replace");
				}
				asgi_ws_send_close(c, ev.code, NULL, 0);
			}
			// else: the answer to our close
			asgi_ws_end(c);
			return;
		case UWSGI_WEBSOCKET_ERROR:
			asgi_ws_fail(c, ev.code);
			return;
		default:
			break;
		}

		// the application is not reading: stop taking messages from the client
		if (c->ws_queued > ASGI_IN_HIGH && c->gen == gen && c->state == ASGI_ACTIVE) {
			asgi_buf_append(&c->carry, data, len);
			asgi_conn_stop_read(c);
			return;
		}
	}
}

// the queue has been emptied: take what was left unread, then read again
static void asgi_ws_resume(struct asgi_conn *c) {
	uint64_t gen = c->gen;
	size_t held = asgi_buf_len(&c->carry);

	if (held > 0 && c->ws_state != ASGI_WS_CONNECTING) {
		char *copy = uwsgi_malloc(held);
		memcpy(copy, c->carry.buf + c->carry.pos, held);
		asgi_buf_reset(&c->carry);
		asgi_ws_input(c, copy, held);
		free(copy);
	}
	if (c->gen == gen && c->state == ASGI_ACTIVE && c->ws_queued <= ASGI_IN_HIGH) {
		asgi_conn_start_read(c);
	}
}

PyObject *asgi_ws_receive(struct asgi_callable *ac) {
	struct asgi_conn *c = ac->conn;

	// the connection is over: what it left for the application, then how it ended
	if (c->gen != ac->gen || c->state != ASGI_ACTIVE) {
		struct asgi_msg *msg = (struct asgi_msg *) ac->ptr;
		if (msg) {
			PyObject *message = msg->message;
			ac->ptr = msg->next;
			free(msg);
			return asgi_ready_new(message);
		}
		PyObject *message = asgi_ws_disconnect_message(ac->arg ? ac->arg : 1006, NULL);
		if (!message)
			return NULL;
		return asgi_ready_new(message);
	}

	if (!c->ws_connect_delivered) {
		c->ws_connect_delivered = 1;
		PyObject *message = PyDict_New();
		if (!message || PyDict_SetItem(message, uasgi.s_type, uasgi.s_websocket_connect)) {
			Py_XDECREF(message);
			return NULL;
		}
		return asgi_ready_new(message);
	}

	if (c->ws_head) {
		struct asgi_msg *msg = c->ws_head;
		PyObject *message = msg->message;
		c->ws_head = msg->next;
		if (!c->ws_head)
			c->ws_tail = NULL;
		c->ws_queued -= msg->size;
		free(msg);
		if (!c->ws_head && !c->reading) {
			asgi_ws_resume(c);
		}
		return asgi_ready_new(message);
	}

	// the application is about to wait: what it sent goes out now
	if (asgi_conn_flush(c)) {
		asgi_request_finish(c, 1);
		return asgi_ws_receive(ac);
	}

	if (c->recv_fut) {
		Py_INCREF(c->recv_fut);
		return c->recv_fut;
	}
	PyObject *fut = PyObject_CallNoArgs(uasgi.create_future);
	if (!fut)
		return NULL;
	c->recv_fut = fut;
	Py_INCREF(fut);
	return fut;
}

static PyObject *asgi_ws_closed_error() {
	PyErr_SetString(PyExc_OSError, "the WebSocket connection is closed");
	return NULL;
}

// websocket.accept: answer the handshake with 101
static PyObject *asgi_ws_accept(struct asgi_conn *c, PyObject *message) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	char accept[28];

	uwsgi.wsgi_req = wsgi_req;

	if (uwsgi_websocket_accept_key(wsgi_req->http_sec_websocket_key, wsgi_req->http_sec_websocket_key_len, accept) || uwsgi_response_prepare_headers(wsgi_req, "101 Switching Protocols", 23) || uwsgi_response_add_header(wsgi_req, "Upgrade", 7, "websocket", 9)
		|| uwsgi_response_add_header(wsgi_req, "Connection", 10, "Upgrade", 7) || uwsgi_response_add_header(wsgi_req, "Sec-WebSocket-Accept", 20, accept, 28)) {
		PyErr_SetString(PyExc_RuntimeError, "unable to prepare the WebSocket handshake response");
		return NULL;
	}

	PyObject *subprotocol = PyDict_GetItemWithError(message, uasgi.s_subprotocol);
	if (!subprotocol && PyErr_Occurred())
		return NULL;
	if (subprotocol && subprotocol != Py_None) {
		Py_ssize_t len = 0;
		const char *name = PyUnicode_AsUTF8AndSize(subprotocol, &len);
		if (!name)
			return NULL;
		if (len > 0 && uwsgi_response_add_header(wsgi_req, "Sec-WebSocket-Protocol", 22, (char *) name, len)) {
			PyErr_SetString(PyExc_RuntimeError, "unable to add the WebSocket subprotocol");
			return NULL;
		}
		if (len > 0) {
			asgi_ws_logvar(wsgi_req, "ws_protocol", (char *) name, len);
		}
	}

	PyObject *headers = PyDict_GetItemWithError(message, uasgi.s_headers);
	if (!headers && PyErr_Occurred())
		return NULL;
	if (headers && asgi_http_add_headers(c, headers))
		return NULL;

	if (uwsgi_response_finalize_headers(wsgi_req) != UWSGI_AGAIN) {
		PyErr_SetString(PyExc_RuntimeError, "unable to build the WebSocket handshake response");
		return NULL;
	}

	struct iovec iov;
	iov.iov_base = wsgi_req->headers->buf;
	iov.iov_len = wsgi_req->headers->pos;
	int lost = asgi_conn_writev(c, &iov, 1);
	wsgi_req->headers_size += iov.iov_len;
	wsgi_req->headers_sent = 1;
	c->response_started = 1;
	c->head_sent = 1;
	if (lost) {
		asgi_request_finish(c, 1);
		return asgi_ws_closed_error();
	}

	if (!c->ws_decoder) {
		c->ws_decoder = uwsgi_calloc(sizeof(struct uwsgi_websocket_decoder));
	}
	// text is decoded (and so validated) when it is made a str
	uwsgi_websocket_decoder_init(c->ws_decoder, uwsgi.websockets_max_size * 1024, UWSGI_WEBSOCKET_REQUIRE_MASK);

	c->ws_state = ASGI_WS_OPEN;
	c->ws_last_ping = uwsgi_now();
	c->ws_last_pong = c->ws_last_ping;
	asgi_ws_log_open(c);

	if (uasgi.stopping) {
		asgi_ws_going_away(c);
	}
	else if (asgi_buf_len(&c->carry) > 0) {
		// the client did not wait for the answer to send frames
		asgi_ws_resume(c);
	}

	Py_INCREF(uasgi.done);
	return uasgi.done;
}

// websocket.send
static PyObject *asgi_ws_send_message(struct asgi_conn *c, PyObject *message) {
	char *data = NULL;
	size_t len = 0;
	Py_buffer view;
	int held = 0;
	uint8_t opcode = 0;

	PyObject *bytes = PyDict_GetItemWithError(message, uasgi.s_bytes);
	if (!bytes && PyErr_Occurred())
		return NULL;
	if (bytes && bytes != Py_None) {
		if (asgi_bytes_view(bytes, &data, &len, &view, &held))
			return NULL;
		opcode = UWSGI_WEBSOCKET_BINARY;
	}
	else {
		PyObject *text = PyDict_GetItemWithError(message, uasgi.s_text);
		if (!text && PyErr_Occurred())
			return NULL;
		if (text && text != Py_None) {
			Py_ssize_t text_len = 0;
			data = (char *) PyUnicode_AsUTF8AndSize(text, &text_len);
			if (!data)
				return NULL;
			len = text_len;
			opcode = UWSGI_WEBSOCKET_TEXT;
		}
	}

	if (opcode) {
		c->ws_out_msgs++;
		c->ws_out_bytes += len;
		int lost = asgi_ws_frame(c, opcode, data, len, 1);
		if (held)
			PyBuffer_Release(&view);
		if (lost) {
			asgi_request_finish(c, 1);
			return asgi_ws_closed_error();
		}
		// let the client catch up before taking more
		if (asgi_buf_len(&c->out) > ASGI_OUT_HIGH) {
			if (!c->drain_fut) {
				c->drain_fut = PyObject_CallNoArgs(uasgi.create_future);
				if (!c->drain_fut)
					return NULL;
			}
			Py_INCREF(c->drain_fut);
			return c->drain_fut;
		}
	}

	Py_INCREF(uasgi.done);
	return uasgi.done;
}

// websocket.close on an open connection
static PyObject *asgi_ws_send_close_message(struct asgi_conn *c, PyObject *message) {
	long code = 1000;
	const char *reason = NULL;
	Py_ssize_t reason_len = 0;

	PyObject *py_code = PyDict_GetItemWithError(message, uasgi.s_code);
	if (!py_code && PyErr_Occurred())
		return NULL;
	if (py_code && py_code != Py_None) {
		code = PyLong_AsLong(py_code);
		if (code == -1 && PyErr_Occurred())
			return NULL;
		if (code < 1000 || code > 4999) {
			PyErr_SetString(PyExc_ValueError, "invalid WebSocket close code");
			return NULL;
		}
	}
	PyObject *py_reason = PyDict_GetItemWithError(message, uasgi.s_reason);
	if (!py_reason && PyErr_Occurred())
		return NULL;
	if (py_reason && py_reason != Py_None) {
		reason = PyUnicode_AsUTF8AndSize(py_reason, &reason_len);
		if (!reason)
			return NULL;
	}

	// the application gets the end of the connection right after closing it
	c->ws_code = code;
	asgi_ws_push(c, asgi_ws_disconnect_message(code, reason_len > 0 ? py_reason : NULL), 0);
	c->ws_disconnect_queued = 1;

	asgi_ws_close(c, code, (char *) reason, reason_len);

	Py_INCREF(uasgi.done);
	return uasgi.done;
}

PyObject *asgi_ws_send(struct asgi_conn *c, uint64_t gen, PyObject *message) {
	Py_ssize_t tlen = 0;

	if (!PyDict_Check(message)) {
		PyErr_SetString(PyExc_TypeError, "an ASGI message must be a dict");
		return NULL;
	}
	PyObject *type = PyDict_GetItemWithError(message, uasgi.s_type);
	if (!type) {
		if (!PyErr_Occurred())
			PyErr_SetString(PyExc_RuntimeError, "ASGI message without a type");
		return NULL;
	}
	const char *t = PyUnicode_AsUTF8AndSize(type, &tlen);
	if (!t)
		return NULL;

	// the connection is over
	if (c->gen != gen || c->state != ASGI_ACTIVE || c->disconnected) {
		return asgi_ws_closed_error();
	}

	if (c->ws_state == ASGI_WS_OPEN) {
		if (tlen == 14 && !memcmp(t, "websocket.send", 14)) {
			return asgi_ws_send_message(c, message);
		}
		if (tlen == 15 && !memcmp(t, "websocket.close", 15)) {
			return asgi_ws_send_close_message(c, message);
		}
		PyErr_Format(PyExc_RuntimeError, "expected ASGI message 'websocket.send' or 'websocket.close', but got '%U'", type);
		return NULL;
	}

	if (c->ws_state == ASGI_WS_CLOSING) {
		PyErr_Format(PyExc_RuntimeError, "unexpected ASGI message '%U' after 'websocket.close'", type);
		return NULL;
	}

	// the handshake is not answered yet
	if (c->response_started) {
		// it is being denied with an HTTP response
		if (tlen == 28 && !memcmp(t, "websocket.http.response.body", 28)) {
			return asgi_http_send_body(c, message);
		}
		PyErr_Format(PyExc_RuntimeError, "expected ASGI message 'websocket.http.response.body', but got '%U'", type);
		return NULL;
	}
	if (tlen == 16 && !memcmp(t, "websocket.accept", 16)) {
		return asgi_ws_accept(c, message);
	}
	if (tlen == 29 && !memcmp(t, "websocket.http.response.start", 29)) {
		return asgi_http_send_start(c, message);
	}
	if (tlen == 15 && !memcmp(t, "websocket.close", 15)) {
		// closing instead of accepting refuses the handshake
		asgi_http_error_response(c, 403, "", NULL, NULL);
		Py_INCREF(uasgi.done);
		return uasgi.done;
	}
	PyErr_Format(PyExc_RuntimeError, "expected ASGI message 'websocket.accept', 'websocket.close' or 'websocket.http.response.start', but got '%U'", type);
	return NULL;
}

/*
	The request is ending (asgi_request_finish): the application still has
	to learn about it. Its receive() takes over whatever is queued.
*/
void asgi_ws_finish(struct asgi_conn *c) {
	struct asgi_callable *receive = (struct asgi_callable *) c->ws_receive;

	// a refused handshake is an ordinary HTTP request in the log
	if (c->ws_state == ASGI_WS_OPEN || c->ws_state == ASGI_WS_CLOSING) {
		asgi_ws_log_close(c);
	}

	if (!c->ws_disconnect_queued) {
		asgi_ws_push(c, asgi_ws_disconnect_message(c->ws_code, c->ws_reason), 0);
		c->ws_disconnect_queued = 1;
	}

	if (receive) {
		receive->ptr = c->ws_head;
		receive->arg = c->ws_code;
	}
	else {
		asgi_ws_free_messages(c->ws_head);
	}
	c->ws_head = NULL;
	c->ws_tail = NULL;
	c->ws_queued = 0;

	// a receive() that waits after the application got its disconnect
	if (c->recv_fut) {
		PyObject *message = asgi_ws_disconnect_message(c->ws_code, NULL);
		if (message) {
			asgi_future_resolve(&c->recv_fut, message);
			Py_DECREF(message);
		}
		else {
			PyErr_Clear();
		}
	}

	Py_CLEAR(c->ws_receive);
	Py_CLEAR(c->ws_reason);
}

// the application task has ended and the request has not
void asgi_ws_task_finished(struct asgi_conn *c, int failed) {
	if (c->ws_state == ASGI_WS_CONNECTING) {
		if (c->response_started) {
			// a denial response that was never completed
			asgi_request_finish(c, 1);
			return;
		}
		if (!failed) {
			uwsgi_log("[asgi] the application returned without completing the WebSocket handshake\n");
		}
		asgi_http_error_response(c, 500, "Internal Server Error", NULL, NULL);
		return;
	}
	if (c->ws_state == ASGI_WS_OPEN) {
		// nobody is left to talk to the client
		c->ws_code = failed ? 1011 : 1000;
		c->ws_disconnect_queued = 1;
		asgi_ws_close(c, c->ws_code, NULL, 0);
	}
}

// the worker is stopping
void asgi_ws_going_away(struct asgi_conn *c) {
	if (c->ws_state != ASGI_WS_OPEN)
		return;
	c->ws_code = 1012;
	asgi_ws_push(c, asgi_ws_disconnect_message(1012, NULL), 0);
	c->ws_disconnect_queued = 1;
	asgi_ws_close(c, 1012, NULL, 0);
}

// once a second: keepalive and the time allowed to a closing handshake
void asgi_ws_tick(struct asgi_conn *c, time_t now) {
	if (c->ws_state == ASGI_WS_CLOSING) {
		if (now > c->ws_deadline) {
			asgi_request_finish(c, 1);
		}
		return;
	}
	if (c->ws_state != ASGI_WS_OPEN || uwsgi.websockets_ping_freq <= 0)
		return;

	if (c->ws_last_pong < c->ws_last_ping) {
		// a ping is waiting for its pong
		if (now - c->ws_last_ping > uwsgi.websockets_pong_tolerance) {
			uwsgi_log("[asgi] no WebSocket pong from %.*s in %d seconds, closing the connection\n", c->wsgi_req->remote_addr_len, c->wsgi_req->remote_addr, uwsgi.websockets_pong_tolerance);
			asgi_request_finish(c, 1);
		}
		return;
	}
	if (now - c->ws_last_ping >= uwsgi.websockets_ping_freq) {
		c->ws_last_ping = now;
		// the pong must come later than the ping to count
		c->ws_last_pong = now - 1;
		if (asgi_ws_frame(c, UWSGI_WEBSOCKET_PING, NULL, 0, 0)) {
			asgi_request_finish(c, 1);
		}
	}
}
