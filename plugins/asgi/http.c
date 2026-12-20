#include "asgi.h"

/*

	The HTTP side of ASGI: the connection scope, receive() and send().

	The request head has been parsed by the socket's protocol (HTTP, uwsgi,
	...) into uwsgi vars, so the scope is built from them: HTTP_FOO_BAR
	becomes the header "foo-bar". The original spelling of a header name
	(and the difference between "-" and "_") is not available.

*/

// steals the reference to value
static int asgi_dict_set(PyObject *dict, PyObject *key, PyObject *value) {
	if (!value)
		return -1;
	int ret = PyDict_SetItem(dict, key, value);
	Py_DECREF(value);
	return ret;
}

// case-insensitive search of a token in a header value
static int asgi_has_token(const char *value, size_t len, const char *token) {
	size_t tlen = strlen(token);
	size_t i;
	if (len < tlen)
		return 0;
	for (i = 0; i + tlen <= len; i++) {
		if (!strncasecmp(value + i, token, tlen))
			return 1;
	}
	return 0;
}

// a Content-Length value (UINT64_MAX when it is not a number)
static uint64_t asgi_parse_length(const char *value, size_t len) {
	uint64_t n = 0;
	size_t i;
	while (len > 0 && (value[0] == ' ' || value[0] == '\t')) {
		value++;
		len--;
	}
	while (len > 0 && (value[len - 1] == ' ' || value[len - 1] == '\t'))
		len--;
	if (!len)
		return UINT64_MAX;
	for (i = 0; i < len; i++) {
		if (value[i] < '0' || value[i] > '9' || n > (UINT64_MAX - 9) / 10)
			return UINT64_MAX;
		n = n * 10 + (value[i] - '0');
	}
	return n;
}

static char *asgi_http_date() {
	time_t now = uwsgi_now();
	if (now != uasgi.date_at) {
		struct tm tm;
		gmtime_r(&now, &tm);
		strftime(uasgi.date, sizeof(uasgi.date), "%a, %d %b %Y %H:%M:%S GMT", &tm);
		uasgi.date_at = now;
	}
	return uasgi.date;
}

// the address (in "ip") and port of an IP socket address; -1 for anything else
static int asgi_addr_text(struct sockaddr *sa, char *ip, size_t ip_size, int *port) {
	if (sa->sa_family == AF_INET) {
		struct sockaddr_in *sin = (struct sockaddr_in *) sa;
		if (!inet_ntop(AF_INET, &sin->sin_addr, ip, ip_size))
			return -1;
		*port = ntohs(sin->sin_port);
		return 0;
	}
#ifdef AF_INET6
	if (sa->sa_family == AF_INET6) {
		struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *) sa;
		if (!inet_ntop(AF_INET6, &sin6->sin6_addr, ip, ip_size))
			return -1;
		*port = ntohs(sin6->sin6_port);
		return 0;
	}
#endif
	return -1;
}

// ("address", port) for an IP socket address, None for anything else
static PyObject *asgi_addr_tuple(struct sockaddr *sa) {
	char ip[INET6_ADDRSTRLEN + 1];
	int port = 0;
	if (asgi_addr_text(sa, ip, sizeof(ip), &port))
		Py_RETURN_NONE;
	return Py_BuildValue("(si)", ip, port);
}

// is the client of an HTTP connection a trusted proxy? It is the same for all of its requests
static int asgi_conn_client_trusted(struct asgi_conn *c) {
	if (c->client_trusted < 0 && c->proxied) {
		c->client_trusted = asgi_proxy_trusted(c->remote_addr, c->remote_addr_len);
	}
	if (c->client_trusted < 0) {
		struct sockaddr *sa = (struct sockaddr *) &c->wsgi_req->client_addr;
		char ip[INET6_ADDRSTRLEN + 1];
		int port = 0;
		if (sa->sa_family == AF_UNIX)
			c->client_trusted = asgi_proxy_trusted_unix();
		else if (!asgi_addr_text(sa, ip, sizeof(ip), &port))
			c->client_trusted = asgi_proxy_trusted(ip, strlen(ip));
		else
			c->client_trusted = 0;
	}
	return c->client_trusted;
}

// ("address", port) from a pair of uwsgi vars
static PyObject *asgi_var_tuple(struct wsgi_request *wsgi_req, char *addr_key, char *port_key) {
	uint16_t addr_len = 0, port_len = 0;
	char *addr = uwsgi_get_var(wsgi_req, addr_key, strlen(addr_key), &addr_len);
	char *port = uwsgi_get_var(wsgi_req, port_key, strlen(port_key), &port_len);
	if (!addr)
		Py_RETURN_NONE;
	return Py_BuildValue("(s#i)", addr, (Py_ssize_t) addr_len, port ? (int) uwsgi_str_num(port, port_len) : 0);
}

static void asgi_http_connection_header(struct asgi_conn *c, char *value, size_t len) {
	if (asgi_has_token(value, len, "upgrade")) {
		c->req_conn_upgrade = 1;
	}
	if (asgi_has_token(value, len, "close")) {
		c->keepalive = 0;
	}
	else if (c->is_http && !c->http11 && asgi_has_token(value, len, "keep-alive")) {
		c->keepalive = 1;
	}
}

/*
	Request heads on HTTP sockets: llhttp

	llhttp (Node.js's HTTP/1.x parser, vendored in llhttp/) parses the whole
	request stream of an HTTP socket: the head, then the body, chunked or
	not. A head is read into wsgi_req->proto_parser_buf, so its parts stay
	where they are and the callbacks only note their offsets (a part split
	between two reads is contiguous in the buffer). Once the head is complete
	the engine checks what llhttp leaves to the server, and builds the
	request vars uWSGI's own HTTP parser would have built: the request log,
	static files and the uwsgi.* functions work on those. The scope's headers
	come from the head itself, as they were sent.

	The parser pauses at the end of each request (on_message_complete): what
	follows is the next request, or WebSocket frames after a handshake.
*/

static int asgi_on_method(llhttp_t *p, const char *at, size_t len) {
	struct asgi_conn *c = p->data;
	if (!c->method_len)
		c->method = at - (char *) c->wsgi_req->proto_parser_buf;
	c->method_len += len;
	return 0;
}

static int asgi_on_url(llhttp_t *p, const char *at, size_t len) {
	struct asgi_conn *c = p->data;
	if (!c->url_len)
		c->url = at - (char *) c->wsgi_req->proto_parser_buf;
	c->url_len += len;
	return 0;
}

static int asgi_on_header_field(llhttp_t *p, const char *at, size_t len) {
	struct asgi_conn *c = p->data;
	// the trailer fields of a chunked body (not in the head buffer) are not passed on
	if (c->head_done)
		return 0;
	if (c->hdr_state != 1) {
		if (c->nhdrs >= uasgi.max_headers) {
			c->head_status = 431;
			return -1;
		}
		if (c->nhdrs == c->hdrs_cap) {
			uint16_t cap = c->hdrs_cap ? c->hdrs_cap * 2 : 32;
			struct asgi_hdr *tmp = realloc(c->hdrs, sizeof(struct asgi_hdr) * cap);
			if (!tmp) {
				uwsgi_error("asgi_on_header_field()/realloc()");
				exit(1);
			}
			c->hdrs = tmp;
			c->hdrs_cap = cap;
		}
		struct asgi_hdr *h = &c->hdrs[c->nhdrs++];
		h->name = at - (char *) c->wsgi_req->proto_parser_buf;
		h->name_len = 0;
		h->value = h->name;
		h->value_len = 0;
		c->hdr_state = 1;
	}
	c->hdrs[c->nhdrs - 1].name_len += len;
	return 0;
}

static int asgi_on_header_value(llhttp_t *p, const char *at, size_t len) {
	struct asgi_conn *c = p->data;
	if (c->head_done)
		return 0;
	struct asgi_hdr *h = &c->hdrs[c->nhdrs - 1];
	if (c->hdr_state != 2) {
		h->value = at - (char *) c->wsgi_req->proto_parser_buf;
		h->value_len = 0;
		c->hdr_state = 2;
	}
	h->value_len += len;
	return 0;
}

// llhttp drops the whitespace before a value, not the one after it
static int asgi_on_header_value_complete(llhttp_t *p) {
	struct asgi_conn *c = p->data;
	if (c->head_done)
		return 0;
	struct asgi_hdr *h = &c->hdrs[c->nhdrs - 1];
	char *buf = c->wsgi_req->proto_parser_buf;
	while (h->value_len > 0 && (buf[h->value + h->value_len - 1] == ' ' || buf[h->value + h->value_len - 1] == '\t'))
		h->value_len--;
	c->hdr_state = 0;
	return 0;
}

static int asgi_on_headers_complete(llhttp_t *p) {
	struct asgi_conn *c = p->data;
	c->head_done = 1;
	return 0;
}

static int asgi_on_body(llhttp_t *p, const char *at, size_t len) {
	struct asgi_conn *c = p->data;
	asgi_buf_append(&c->in, at, len);
	return 0;
}

static int asgi_on_message_complete(llhttp_t *p) {
	struct asgi_conn *c = p->data;
	c->body_complete = 1;
	return HPE_PAUSED;
}

void asgi_http_parser_init() {
	llhttp_settings_t *s = &uasgi.llhttp_settings;
	llhttp_settings_init(s);
	s->on_method = asgi_on_method;
	s->on_url = asgi_on_url;
	s->on_header_field = asgi_on_header_field;
	s->on_header_value = asgi_on_header_value;
	s->on_header_value_complete = asgi_on_header_value_complete;
	s->on_headers_complete = asgi_on_headers_complete;
	s->on_body = asgi_on_body;
	s->on_message_complete = asgi_on_message_complete;
	// the request vars (about 16 of the engine's own, one per distinct header) must fit in --max-vars
	int max = (uwsgi.vec_size - (4 + 1)) / 2 - 16;
	uasgi.max_headers = max < 16 ? 16 : max;
}

// a new HTTP connection (wsgi_req is accepted)
void asgi_http_conn_setup(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;

	llhttp_init(&c->parser, HTTP_REQUEST, &uasgi.llhttp_settings);
	c->parser.data = c;
	c->proxy_done = 0;
	c->proxied = 0;
	c->remote_port_len = 0;
	c->server_addr_len = 0;
	c->server_port_len = 0;

	// REMOTE_ADDR as uWSGI's HTTP parser writes it (an IPv4-mapped IPv6 address as IPv4)
	c->remote_addr[0] = 0;
	if (wsgi_req->client_addr.sin.sin_family == AF_INET6) {
		struct sockaddr_in6 *sin6 = &wsgi_req->client_addr.sin6;
		if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) {
			inet_ntop(AF_INET, &sin6->sin6_addr.s6_addr[12], c->remote_addr, sizeof(c->remote_addr));
		}
		else {
			inet_ntop(AF_INET6, &sin6->sin6_addr, c->remote_addr, sizeof(c->remote_addr));
		}
		c->remote_port_len = snprintf(c->remote_port, sizeof(c->remote_port), "%u", ntohs(sin6->sin6_port));
	}
	else {
		inet_ntop(AF_INET, &wsgi_req->client_addr.sin.sin_addr, c->remote_addr, sizeof(c->remote_addr));
		if (wsgi_req->client_addr.sin.sin_family == AF_INET)
			c->remote_port_len = snprintf(c->remote_port, sizeof(c->remote_port), "%u", ntohs(wsgi_req->client_addr.sin.sin_port));
	}
	c->remote_addr_len = strlen(c->remote_addr);
}

// copy at most size - 1 bytes and terminate them
static uint8_t asgi_copy_field(char *dst, size_t size, char *src, uint16_t len) {
	if (len >= size)
		len = size - 1;
	memcpy(dst, src, len);
	dst[len] = 0;
	return len;
}

/*
	--enable-proxy-protocol: a PROXY v1 line may come before the first
	request of a connection. Returns 0 when it is taken (or absent), 1 when
	more bytes are needed, -1 when it is invalid.
*/
static int asgi_http_proxy_line(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	char *buf = wsgi_req->proto_parser_buf;
	size_t pos = wsgi_req->proto_parser_pos;

	if (memcmp(buf, "PROXY ", UMIN(pos, 6))) {
		c->proxy_done = 1;
		return 0;
	}
	char *lf = memchr(buf, '\n', pos);
	if (!lf)
		return pos > 107 ? -1 : 1;

	char *src = NULL, *dst = NULL, *src_port = NULL, *dst_port = NULL;
	uint16_t src_len = 0, dst_len = 0, src_port_len = 0, dst_port_len = 0;
	proxy1_parse(buf, lf + 1, &src, &src_len, &dst, &dst_len, &src_port, &src_port_len, &dst_port, &dst_port_len);
	if (src) {
		c->proxied = 1;
		c->remote_addr_len = asgi_copy_field(c->remote_addr, sizeof(c->remote_addr), src, src_len);
		c->remote_port_len = src_port ? asgi_copy_field(c->remote_port, sizeof(c->remote_port), src_port, src_port_len) : 0;
	}
	if (dst) {
		c->server_addr_len = asgi_copy_field(c->server_addr, sizeof(c->server_addr), dst, dst_len);
		c->server_port_len = dst_port ? asgi_copy_field(c->server_port, sizeof(c->server_port), dst_port, dst_port_len) : 0;
	}

	// the request starts after the line
	size_t used = (lf + 1) - buf;
	memmove(buf, buf + used, pos - used);
	wsgi_req->proto_parser_pos -= used;
	c->proxy_done = 1;
	return 0;
}

// llhttp's verdict on a request it refused, as an HTTP status
static int asgi_http_parse_status(struct asgi_conn *c, llhttp_errno_t err) {
	if (c->head_status)
		return c->head_status;
	switch (err) {
	case HPE_INVALID_VERSION:
		// a version that is not HTTP/1.0 or 1.1, or a malformed request line after one
		return (c->parser.http_major == 1 && c->parser.http_minor <= 1) ? 400 : 505;
	case HPE_PAUSED_H2_UPGRADE:
		return 505;
	default:
		return 400;
	}
}

// the authority of a Host header: no path, query, fragment, userinfo or whitespace
static int asgi_http_host_valid(const char *v, size_t len) {
	size_t i;
	for (i = 0; i < len; i++) {
		char ch = v[i];
		if (ch == '/' || ch == '?' || ch == '#' || ch == '@' || ch == ' ' || ch == '\t' || ch == '\\')
			return 0;
	}
	return 1;
}

/*
	What llhttp leaves to the server (RFC 9112): the HTTP version, Host,
	the transfer codings, the request-target forms. Sets c->head_status when
	the request is refused.
*/
static void asgi_http_check_head(struct asgi_conn *c) {
	llhttp_t *p = &c->parser;
	char *buf = c->wsgi_req->proto_parser_buf;
	int i, hosts = 0, codings = 0, unknown = 0;

	if (p->http_major != 1 || p->http_minor > 1) {
		c->head_status = 505;
		return;
	}
	// a tunnel cannot be an ASGI application
	if (p->method == HTTP_CONNECT) {
		c->head_status = 501;
		return;
	}
	// "*" only for a server-wide OPTIONS
	if (c->url_len == 1 && buf[c->url] == '*' && p->method != HTTP_OPTIONS) {
		c->head_status = 400;
		return;
	}

	for (i = 0; i < c->nhdrs; i++) {
		struct asgi_hdr *h = &c->hdrs[i];
		char *name = buf + h->name, *value = buf + h->value;
		if (h->name_len == 4 && !strncasecmp(name, "host", 4)) {
			hosts++;
			if (!asgi_http_host_valid(value, h->value_len)) {
				c->head_status = 400;
				return;
			}
		}
		else if (h->name_len == 17 && !strncasecmp(name, "transfer-encoding", 17)) {
			// llhttp makes sure chunked is the last coding: any other one is unknown here
			char *v = value, *end = value + h->value_len;
			while (v < end) {
				char *comma = memchr(v, ',', end - v);
				char *e = comma ? comma : end;
				char *a = v, *b = e;
				while (a < b && (*a == ' ' || *a == '\t'))
					a++;
				while (b > a && (b[-1] == ' ' || b[-1] == '\t'))
					b--;
				codings++;
				if (b - a != 7 || strncasecmp(a, "chunked", 7))
					unknown = 1;
				v = comma ? comma + 1 : end;
			}
		}
	}

	// HTTP/1.1 requires exactly one Host (RFC 9112 3.2), HTTP/1.0 at most one
	if (hosts > 1 || (p->http_minor == 1 && hosts == 0)) {
		c->head_status = 400;
		return;
	}
	if (codings) {
		// a transfer coding in HTTP/1.0 means faulty framing (RFC 9112 6.1)
		if (p->http_minor == 0) {
			c->head_status = 400;
			return;
		}
		if (unknown || codings > 1) {
			c->head_status = 501;
			return;
		}
	}
}

// add a request var: -1 when the vars buffer is full
static int asgi_req_var(struct wsgi_request *wsgi_req, char *key, uint16_t keylen, char *val, size_t vallen) {
	if (vallen > 0xffff)
		return -1;
	uint16_t n = proto_base_add_uwsgi_var(wsgi_req, key, keylen, val, vallen);
	if (!n)
		return -1;
	wsgi_req->uh->pktsize += n;
	return 0;
}

// a header name as a CGI var name (HTTP_ prefix included): its length
static size_t asgi_cgi_name(char *dst, char *name, size_t len) {
	size_t i, prefix = 5;
	if ((len == 14 && !strncasecmp(name, "content-length", 14)) || (len == 12 && !strncasecmp(name, "content-type", 12))) {
		prefix = 0;
	}
	else {
		memcpy(dst, "HTTP_", 5);
	}
	for (i = 0; i < len; i++) {
		char ch = name[i];
		if (ch == '-')
			ch = '_';
		else if (ch >= 'a' && ch <= 'z')
			ch -= 32;
		dst[prefix + i] = ch;
	}
	return prefix + len;
}

// header names that are the same CGI var (case and - against _ ignored)
static int asgi_cgi_same(char *a, char *b, size_t len) {
	size_t i;
	for (i = 0; i < len; i++) {
		char x = a[i], y = b[i];
		if (x == '-')
			x = '_';
		if (y == '-')
			y = '_';
		if (x >= 'a' && x <= 'z')
			x -= 32;
		if (y >= 'a' && y <= 'z')
			y -= 32;
		if (x != y)
			return 0;
	}
	return 1;
}

/*
	The request vars uWSGI's HTTP parser would have built from this head
	(proto/http.c http_parse()), so that uwsgi_parse_vars() and everything
	after it (request log, static files, uwsgi.* functions) work as for any
	uWSGI request. The differences: an absolute-form target gives its path
	and query, a HTTP/1.x version other than 1.0 is HTTP/1.1, and
	REMOTE_PORT is set. Returns -1 when they do not fit the vars buffer.
*/
static int asgi_http_build_vars(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	llhttp_t *p = &c->parser;
	char *buf = wsgi_req->proto_parser_buf;
	static char key[65536 + 8];
	int i, j;

	if (asgi_req_var(wsgi_req, "REQUEST_METHOD", 14, buf + c->method, c->method_len))
		return -1;

	// the target: origin-form, or the path and query of an absolute-form
	char *url = buf + c->url;
	size_t url_len = c->url_len;
	char *slash_query = NULL;
	if ((url_len > 7 && !strncasecmp(url, "http://", 7)) || (url_len > 8 && !strncasecmp(url, "https://", 8))) {
		char *authority = memchr(url, ':', url_len) + 3;
		char *end = url + url_len, *q = authority;
		while (q < end && *q != '/' && *q != '?')
			q++;
		if (q == end) {
			url = "/";
			url_len = 1;
		}
		else if (*q == '?') {
			// no path: "/" and the query
			slash_query = uwsgi_concat2n("/", 1, q, end - q);
			url = slash_query;
			url_len = 1 + (end - q);
		}
		else {
			url_len = end - q;
			url = q;
		}
	}
	char *qm = memchr(url, '?', url_len);
	size_t path_len = qm ? (size_t) (qm - url) : url_len;
	int failed = asgi_req_var(wsgi_req, "REQUEST_URI", 11, url, url_len);
	if (!failed) {
		char *path_info = uwsgi_malloc(path_len + 1);
		uint16_t decoded_len = path_len;
		http_url_decode(url, &decoded_len, path_info);
		failed = asgi_req_var(wsgi_req, "PATH_INFO", 9, path_info, decoded_len);
		free(path_info);
	}
	if (!failed)
		failed = asgi_req_var(wsgi_req, "QUERY_STRING", 12, qm ? qm + 1 : "", qm ? url_len - path_len - 1 : 0);
	free(slash_query);
	if (failed)
		return -1;

	if (asgi_req_var(wsgi_req, "SERVER_PROTOCOL", 15, p->http_minor ? "HTTP/1.1" : "HTTP/1.0", 8))
		return -1;
	if (!uwsgi.manage_script_name && asgi_req_var(wsgi_req, "SCRIPT_NAME", 11, "", 0))
		return -1;
	if (asgi_req_var(wsgi_req, "SERVER_NAME", 11, uwsgi.hostname, uwsgi.hostname_len))
		return -1;
	if (c->server_addr_len) {
		if (asgi_req_var(wsgi_req, "SERVER_ADDR", 11, c->server_addr, c->server_addr_len))
			return -1;
		if (c->server_port_len && asgi_req_var(wsgi_req, "SERVER_PORT", 11, c->server_port, c->server_port_len))
			return -1;
	}
	else {
		char *server_port = strrchr(wsgi_req->socket->name, ':');
		if (asgi_req_var(wsgi_req, "SERVER_PORT", 11, server_port ? server_port + 1 : "80", server_port ? strlen(server_port + 1) : 2))
			return -1;
	}
	if (asgi_req_var(wsgi_req, "REMOTE_ADDR", 11, c->remote_addr, c->remote_addr_len))
		return -1;
	if (c->remote_port_len && asgi_req_var(wsgi_req, "REMOTE_PORT", 11, c->remote_port, c->remote_port_len))
		return -1;
	if (wsgi_req->https_len > 0 && asgi_req_var(wsgi_req, "HTTPS", 5, wsgi_req->https, wsgi_req->https_len))
		return -1;

	// headers, in order; repeated ones (by CGI name) joined with ", " into the first
	for (i = 0; i < c->nhdrs; i++) {
		struct asgi_hdr *h = &c->hdrs[i];
		char *name = buf + h->name;
		int repeated = 0, more = 0;
		for (j = 0; j < i && !repeated; j++)
			repeated = c->hdrs[j].name_len == h->name_len && asgi_cgi_same(buf + c->hdrs[j].name, name, h->name_len);
		if (repeated)
			continue;
		for (j = i + 1; j < c->nhdrs && !more; j++)
			more = c->hdrs[j].name_len == h->name_len && asgi_cgi_same(buf + c->hdrs[j].name, name, h->name_len);
		size_t keylen = asgi_cgi_name(key, name, h->name_len);
		if (!more) {
			if (asgi_req_var(wsgi_req, key, keylen, buf + h->value, h->value_len))
				return -1;
			continue;
		}
		struct uwsgi_buffer *ub = uwsgi_buffer_new(h->value_len + 64);
		int bad = uwsgi_buffer_append(ub, buf + h->value, h->value_len);
		for (j = i + 1; j < c->nhdrs && !bad; j++) {
			struct asgi_hdr *o = &c->hdrs[j];
			if (o->name_len == h->name_len && asgi_cgi_same(buf + o->name, name, h->name_len))
				bad = uwsgi_buffer_append(ub, ", ", 2) || uwsgi_buffer_append(ub, buf + o->value, o->value_len);
		}
		if (!bad)
			bad = asgi_req_var(wsgi_req, key, keylen, ub->buf, ub->pos);
		uwsgi_buffer_destroy(ub);
		if (bad)
			return -1;
	}

	wsgi_req->uh->modifier1 = uwsgi.http_modifier1;
	wsgi_req->uh->modifier2 = uwsgi.http_modifier2;
	return 0;
}

/*
	n more bytes of an HTTP request head are in proto_parser_buf at
	proto_parser_pos. Returns UWSGI_AGAIN when the head is not complete yet,
	UWSGI_OK when it is (or when the request is refused: c->head_status),
	-1 when the connection is to be dropped without an answer.

	When the head is complete, proto_parser_remains says how many bytes
	after the request (its body included) are in the buffer.
*/
int asgi_http_head_feed(struct asgi_conn *c, size_t n) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	wsgi_req->proto_parser_pos += n;

	if (uwsgi.enable_proxy_protocol && !c->proxy_done) {
		int ret = asgi_http_proxy_line(c);
		if (ret > 0)
			return UWSGI_AGAIN;
		if (ret < 0)
			return -1;
	}

	char *buf = wsgi_req->proto_parser_buf;
	size_t pos = wsgi_req->proto_parser_pos;
	if (pos == c->head_parsed)
		return UWSGI_AGAIN;
	llhttp_errno_t err = llhttp_execute(&c->parser, buf + c->head_parsed, pos - c->head_parsed);
	c->head_parsed = pos;

	if (err == HPE_OK) {
		if (!c->head_done) {
			if (pos >= uwsgi.buffer_size) {
				c->head_status = 431;
				return UWSGI_OK;
			}
			return UWSGI_AGAIN;
		}
		// the body goes on in the next reads
		wsgi_req->proto_parser_remains = 0;
	}
	else if (err == HPE_PAUSED || err == HPE_PAUSED_UPGRADE) {
		const char *stop = llhttp_get_error_pos(&c->parser);
		wsgi_req->proto_parser_remains = (buf + pos) - stop;
		wsgi_req->proto_parser_remains_buf = (char *) stop;
	}
	else {
		c->head_status = asgi_http_parse_status(c, err);
		return UWSGI_OK;
	}

	asgi_http_check_head(c);
	if (!c->head_status && asgi_http_build_vars(c)) {
		uwsgi_log("[asgi] the request vars do not fit in %u bytes, consider increasing --buffer-size\n", uwsgi.buffer_size);
		c->head_status = 431;
	}
	return UWSGI_OK;
}

// the scope's headers, and what the server itself has to obey in them
struct asgi_scope_headers {
	PyObject *list;
	// X-Forwarded-For (repeated headers joined like uvicorn does) and X-Forwarded-Proto
	char *xff;
	size_t xff_len;
	char *xff_joined;
	char *xfp;
	size_t xfp_len;
};

// add a header to the scope (name: lowercased, its reference is taken): -1 with a Python exception
static int asgi_scope_header(struct asgi_conn *c, struct asgi_scope_headers *sh, PyObject *name, char *value, size_t vlen) {
	char *dst = PyBytes_AS_STRING(name);
	size_t klen = PyBytes_GET_SIZE(name);

	if (klen == 10 && !memcmp(dst, "connection", 10)) {
		asgi_http_connection_header(c, value, vlen);
	}
	else if (klen == 15 && !memcmp(dst, "x-forwarded-for", 15)) {
		if (!sh->xff) {
			sh->xff = value;
			sh->xff_len = vlen;
		}
		else {
			char *joined = uwsgi_concat3n(sh->xff, sh->xff_len, ", ", 2, value, vlen);
			free(sh->xff_joined);
			sh->xff = sh->xff_joined = joined;
			sh->xff_len += 2 + vlen;
		}
	}
	else if (klen == 17 && !memcmp(dst, "x-forwarded-proto", 17)) {
		sh->xfp = value;
		sh->xfp_len = vlen;
	}
	else if (klen == 7 && !memcmp(dst, "upgrade", 7)) {
		if (asgi_has_token(value, vlen, "websocket"))
			c->req_upgrade = 1;
	}
	else if (klen == 21 && !memcmp(dst, "sec-websocket-version", 21)) {
		if (vlen == 2 && !memcmp(value, "13", 2))
			c->req_ws_v13 = 1;
	}
	else if (klen == 6 && !memcmp(dst, "expect", 6)) {
		if (c->is_http && c->http11 && asgi_has_token(value, vlen, "100-continue"))
			c->expect_continue = 1;
	}

	PyObject *py_value = PyBytes_FromStringAndSize(value, vlen);
	PyObject *pair = py_value ? PyTuple_Pack(2, name, py_value) : NULL;
	Py_DECREF(name);
	Py_XDECREF(py_value);
	if (!pair || PyList_Append(sh->list, pair)) {
		Py_XDECREF(pair);
		return -1;
	}
	Py_DECREF(pair);
	return 0;
}

static PyObject *asgi_http_scope(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	int i;
	size_t j;

	PyObject *scope = PyDict_New();
	if (!scope)
		return NULL;

	// X-Forwarded-For (repeated headers joined like uvicorn does) and X-Forwarded-Proto
	char *xff = NULL, *xff_joined = NULL, *xfp = NULL;
	size_t xff_len = 0, xfp_len = 0;

	PyObject *headers = PyList_New(0);
	if (!headers)
		goto error;

	struct asgi_scope_headers sh = { headers, NULL, 0, NULL, NULL, 0 };
	if (c->is_http) {
		// exactly as they came: names lowercased, repeated headers kept apart
		char *buf = wsgi_req->proto_parser_buf;
		for (i = 0; i < c->nhdrs; i++) {
			struct asgi_hdr *h = &c->hdrs[i];
			PyObject *name = PyBytes_FromStringAndSize(NULL, h->name_len);
			if (!name)
				break;
			char *dst = PyBytes_AS_STRING(name);
			for (j = 0; j < h->name_len; j++) {
				char ch = buf[h->name + j];
				dst[j] = (ch >= 'A' && ch <= 'Z') ? ch + 32 : ch;
			}
			if (asgi_scope_header(c, &sh, name, buf + h->value, h->value_len))
				break;
		}
	}
	else {
		// from the front end's request vars (uwsgi protocol)
		for (i = 0; i + 1 < wsgi_req->var_cnt; i += 2) {
			char *key = wsgi_req->hvec[i].iov_base;
			size_t klen = wsgi_req->hvec[i].iov_len;
			char *value = wsgi_req->hvec[i + 1].iov_base;
			size_t vlen = wsgi_req->hvec[i + 1].iov_len;

			if (klen > 5 && !memcmp(key, "HTTP_", 5)) {
				key += 5;
				klen -= 5;
			}
			else if ((klen == 12 && !memcmp(key, "CONTENT_TYPE", 12)) || (klen == 14 && !memcmp(key, "CONTENT_LENGTH", 14))) {
				// front-ends pass them even when the request has none
				if (!vlen)
					continue;
			}
			else {
				continue;
			}

			PyObject *name = PyBytes_FromStringAndSize(NULL, klen);
			if (!name)
				break;
			char *dst = PyBytes_AS_STRING(name);
			for (j = 0; j < klen; j++) {
				char ch = key[j];
				if (ch == '_')
					dst[j] = '-';
				else if (ch >= 'A' && ch <= 'Z')
					dst[j] = ch + 32;
				else
					dst[j] = ch;
			}
			if (asgi_scope_header(c, &sh, name, value, vlen))
				break;
		}
	}
	xff = sh.xff;
	xff_len = sh.xff_len;
	xff_joined = sh.xff_joined;
	xfp = sh.xfp;
	xfp_len = sh.xfp_len;
	if (PyErr_Occurred()) {
		Py_DECREF(headers);
		goto error;
	}

	/*
		A websocket handshake (RFC 6455 4.2.1). On a uwsgi (or scgi) socket it
		comes from a front end that tunnels the connection once it gets the
		101, as nginx does with uwsgi_pass: what follows the head is frames,
		like on an HTTP socket.
	*/
	c->ws = c->http11 && c->req_upgrade && c->req_conn_upgrade && wsgi_req->http_sec_websocket_key_len > 0 && wsgi_req->method_len == 3 && !memcmp(wsgi_req->method, "GET", 3);

	PyObject *type = c->ws ? uasgi.s_websocket : uasgi.s_http;
	Py_INCREF(type);
	if (asgi_dict_set(scope, uasgi.s_type, type)) {
		Py_DECREF(headers);
		goto error;
	}
	if (asgi_dict_set(scope, uasgi.s_headers, headers))
		goto error;

	Py_INCREF(uasgi.asgi_info);
	if (asgi_dict_set(scope, uasgi.s_asgi, uasgi.asgi_info))
		goto error;

	PyObject *http_version;
	if (c->http11) {
		http_version = uasgi.s_1_1;
		Py_INCREF(http_version);
	}
	else if (wsgi_req->protocol_len > 5 && !memcmp(wsgi_req->protocol, "HTTP/", 5)) {
		http_version = PyUnicode_FromStringAndSize(wsgi_req->protocol + 5, wsgi_req->protocol_len - 5);
	}
	else {
		http_version = uasgi.s_1_0;
		Py_INCREF(http_version);
	}
	if (asgi_dict_set(scope, uasgi.s_http_version, http_version))
		goto error;

	PyObject *method;
	if (wsgi_req->method_len == 3 && !memcmp(wsgi_req->method, "GET", 3)) {
		method = uasgi.s_get;
		Py_INCREF(method);
	}
	else if (wsgi_req->method_len == 4 && !memcmp(wsgi_req->method, "POST", 4)) {
		method = uasgi.s_post;
		Py_INCREF(method);
	}
	else {
		method = PyUnicode_DecodeLatin1(wsgi_req->method, wsgi_req->method_len, NULL);
	}
	if (asgi_dict_set(scope, uasgi.s_method, method))
		goto error;

	/*
		The scheme: plain on an HTTP socket, what the front end says on a uwsgi
		(or scgi) socket. uWSGI's own request parsing also copies X-Forwarded-Proto
		into wsgi_req->scheme and X-Forwarded-SSL into wsgi_req->https, from
		whoever sends them: they are not used, X-Forwarded-Proto is honoured
		below from trusted proxies only.
	*/
	int secure = 0;
	if (!c->is_http) {
		uint16_t vlen = 0;
		char *v = uwsgi_get_var(wsgi_req, "UWSGI_SCHEME", 12, &vlen);
		if (!v)
			v = uwsgi_get_var(wsgi_req, "REQUEST_SCHEME", 14, &vlen);
		if (v) {
			secure = vlen == 5 && !uwsgi_strnicmp(v, 5, "https", 5);
		}
		else if ((v = uwsgi_get_var(wsgi_req, "HTTPS", 5, &vlen))) {
			secure = vlen > 0 && uwsgi_strnicmp(v, vlen, "off", 3);
		}
	}
	PyObject *scheme;
	if (c->ws)
		scheme = secure ? uasgi.s_wss : uasgi.s_ws;
	else
		scheme = secure ? uasgi.s_https : uasgi.s_http;
	Py_INCREF(scheme);
	if (asgi_dict_set(scope, uasgi.s_scheme, scheme))
		goto error;

	if (asgi_dict_set(scope, uasgi.s_path, PyUnicode_DecodeUTF8(wsgi_req->path_info, wsgi_req->path_info_len, "replace")))
		goto error;

	char *qm = memchr(wsgi_req->uri, '?', wsgi_req->uri_len);
	size_t raw_path_len = qm ? (size_t) (qm - wsgi_req->uri) : wsgi_req->uri_len;
	if (asgi_dict_set(scope, uasgi.s_raw_path, PyBytes_FromStringAndSize(wsgi_req->uri, raw_path_len)))
		goto error;

	if (asgi_dict_set(scope, uasgi.s_query_string, PyBytes_FromStringAndSize(wsgi_req->query_string, wsgi_req->query_string_len)))
		goto error;

	PyObject *root_path;
	if (wsgi_req->script_name_len > 0) {
		root_path = PyUnicode_DecodeUTF8(wsgi_req->script_name, wsgi_req->script_name_len, "replace");
	}
	else {
		root_path = uasgi.empty_str;
		Py_INCREF(root_path);
	}
	if (asgi_dict_set(scope, uasgi.s_root_path, root_path))
		goto error;

	PyObject *client, *server;
	int trusted = 0;
	if (c->is_http) {
		// both ends of an HTTP connection are the same for all of its requests
		if (!c->client) {
			if (c->proxied)
				c->client = Py_BuildValue("(s#i)", c->remote_addr, (Py_ssize_t) c->remote_addr_len, c->remote_port_len ? atoi(c->remote_port) : 0);
			else
				c->client = asgi_addr_tuple((struct sockaddr *) &wsgi_req->client_addr);
		}
		if (!c->server && c->proxied && c->server_addr_len) {
			c->server = Py_BuildValue("(s#i)", c->server_addr, (Py_ssize_t) c->server_addr_len, c->server_port_len ? atoi(c->server_port) : 0);
		}
		if (!c->server) {
			struct sockaddr_storage ss;
			socklen_t ss_len = sizeof(struct sockaddr_storage);
			if (!getsockname(c->fd, (struct sockaddr *) &ss, &ss_len)) {
				c->server = asgi_addr_tuple((struct sockaddr *) &ss);
			}
			else {
				c->server = Py_None;
				Py_INCREF(Py_None);
			}
		}
		client = c->client;
		server = c->server;
		Py_XINCREF(client);
		Py_XINCREF(server);
		if (uasgi.proxy_headers && (xff || xfp))
			trusted = asgi_conn_client_trusted(c);
	}
	else {
		// behind a uwsgi or scgi front end the client is what the front end says
		client = asgi_var_tuple(wsgi_req, "REMOTE_ADDR", "REMOTE_PORT");
		server = asgi_var_tuple(wsgi_req, "SERVER_NAME", "SERVER_PORT");
		if (uasgi.proxy_headers && (xff || xfp)) {
			uint16_t addr_len = 0;
			char *addr = uwsgi_get_var(wsgi_req, "REMOTE_ADDR", 11, &addr_len);
			trusted = addr ? asgi_proxy_trusted(addr, addr_len) : asgi_proxy_trusted(NULL, 0);
		}
	}

	if (trusted && xff) {
		char *host = NULL;
		size_t host_len = 0;
		long port = 0;
		if (asgi_proxy_client(xff, xff_len, &host, &host_len, &port)) {
			Py_XDECREF(client);
			client = Py_BuildValue("(s#l)", host, (Py_ssize_t) host_len, port);
			if (!client) {
				Py_XDECREF(server);
				goto error;
			}
		}
	}
	if (trusted && xfp) {
		PyObject *forwarded_scheme = asgi_proxy_scheme(xfp, xfp_len, c->ws);
		if (forwarded_scheme && PyDict_SetItem(scope, uasgi.s_scheme, forwarded_scheme)) {
			Py_XDECREF(client);
			Py_XDECREF(server);
			goto error;
		}
	}
	if (asgi_dict_set(scope, uasgi.s_client, client)) {
		Py_XDECREF(server);
		goto error;
	}
	if (asgi_dict_set(scope, uasgi.s_server, server))
		goto error;

	if (uasgi.state) {
		if (asgi_dict_set(scope, uasgi.s_state, PyDict_Copy(uasgi.state)))
			goto error;
	}

	/*
		The engine's extension: when the request started (its first bytes
		were read), in seconds since the epoch like time.time(). The request
		log measures %(msecs) from the same moment.
	*/
	{
		PyObject *extensions = PyDict_New();
		PyObject *ours = extensions ? PyDict_New() : NULL;
		int failed = !ours || asgi_dict_set(ours, uasgi.s_start_time, PyFloat_FromDouble((double) ((int64_t) wsgi_req->start_of_request + uasgi.clock_offset) / 1e6)) || PyDict_SetItem(extensions, uasgi.s_uasgi, ours) || PyDict_SetItem(scope, uasgi.s_extensions, extensions);
		// http.response.pathsend (an HTTP response's body can be a file)
		if (!failed && !c->ws) {
			failed = asgi_dict_set(extensions, uasgi.s_http_response_pathsend, PyDict_New());
		}
		Py_XDECREF(ours);
		Py_XDECREF(extensions);
		if (failed)
			goto error;
	}

	if (c->ws && asgi_ws_scope(c, scope))
		goto error;

	free(xff_joined);
	return scope;

error:
	free(xff_joined);
	Py_DECREF(scope);
	return NULL;
}

/*
	Request body bytes, into c->in. Returns how many of them belong to the
	body: what follows is the next request.
*/
size_t asgi_http_body_feed(struct asgi_conn *c, const char *data, size_t len) {
	if (c->body_complete || !len)
		return 0;

	// HTTP sockets: llhttp decodes the body (Content-Length or chunked), and pauses at its end
	if (c->is_http) {
		llhttp_errno_t err = llhttp_execute(&c->parser, data, len);
		if (err == HPE_OK)
			return len;
		if (err == HPE_PAUSED || err == HPE_PAUSED_UPGRADE)
			return llhttp_get_error_pos(&c->parser) - data;
		uwsgi_log("[asgi] invalid request body: %s\n", llhttp_get_error_reason(&c->parser));
		c->body_error = 1;
		c->body_complete = 1;
		c->keepalive = 0;
		return len;
	}

	// uwsgi sockets: Content-Length (front ends do not pass chunked bodies)
	size_t used = UMIN(len, c->body_remaining);
	asgi_buf_append(&c->in, data, used);
	c->body_remaining -= used;
	if (!c->body_remaining)
		c->body_complete = 1;
	return used;
}

PyObject *asgi_http_disconnect_message() {
	PyObject *message = PyDict_New();
	if (!message)
		return NULL;
	if (PyDict_SetItem(message, uasgi.s_type, uasgi.s_http_disconnect)) {
		Py_DECREF(message);
		return NULL;
	}
	return message;
}

// an http.request message with the body received so far
static PyObject *asgi_http_request_message(struct asgi_conn *c) {
	PyObject *message = PyDict_New();
	if (!message)
		return NULL;

	size_t len = asgi_buf_len(&c->in);
	PyObject *body;
	if (len) {
		body = PyBytes_FromStringAndSize(c->in.buf + c->in.pos, len);
	}
	else {
		body = uasgi.empty_bytes;
		Py_INCREF(body);
	}
	if (PyDict_SetItem(message, uasgi.s_type, uasgi.s_http_request) || asgi_dict_set(message, uasgi.s_body, body) || PyDict_SetItem(message, uasgi.s_more_body, c->body_complete ? Py_False : Py_True)) {
		Py_DECREF(message);
		return NULL;
	}

	asgi_buf_reset(&c->in);
	if (c->body_complete)
		c->body_eof_delivered = 1;
	return message;
}

// bytes for the current request have been read from the socket
void asgi_http_input(struct asgi_conn *c, const char *data, size_t len) {
	if (!c->body_complete) {
		size_t used = asgi_http_body_feed(c, data, len);
		data += used;
		len -= used;
		if (c->body_error) {
			asgi_request_finish(c, 1);
			return;
		}
	}
	if (len) {
		asgi_buf_append(&c->carry, data, len);
	}

	if (asgi_buf_len(&c->in) > 0 || (c->body_complete && !c->body_eof_delivered)) {
		if (c->recv_fut) {
			PyObject *message = asgi_http_request_message(c);
			if (!message) {
				asgi_print_exception("receive()");
				return;
			}
			asgi_future_resolve(&c->recv_fut, message);
			Py_DECREF(message);
		}
		else if (asgi_buf_len(&c->in) > ASGI_IN_HIGH) {
			// the application is not reading: let the socket buffer fill
			asgi_conn_stop_read(c);
		}
	}
}

PyObject *asgi_http_receive(struct asgi_conn *c, uint64_t gen) {
	// the request is over (or the client is gone)
	if (c->gen != gen || c->state != ASGI_ACTIVE || c->disconnected) {
		PyObject *message = asgi_http_disconnect_message();
		if (!message)
			return NULL;
		return asgi_ready_new(message);
	}

	if (asgi_buf_len(&c->in) > 0 || (c->body_complete && !c->body_eof_delivered)) {
		PyObject *message = asgi_http_request_message(c);
		if (!message)
			return NULL;
		if (!c->body_complete) {
			asgi_conn_start_read(c);
		}
		return asgi_ready_new(message);
	}

	// the application is about to wait: what it sent goes out now
	if (asgi_conn_flush(c)) {
		asgi_request_finish(c, 1);
		return asgi_http_receive(c, gen);
	}

	// wait for more body, or for the end of the connection
	if (c->recv_fut) {
		Py_INCREF(c->recv_fut);
		return c->recv_fut;
	}

	if (c->expect_continue && !c->body_complete) {
		c->expect_continue = 0;
		if (!c->response_started) {
			struct iovec iov;
			iov.iov_base = "HTTP/1.1 100 Continue\r\n\r\n";
			iov.iov_len = 25;
			asgi_conn_writev(c, &iov, 1);
		}
	}

	PyObject *fut = PyObject_CallNoArgs(uasgi.create_future);
	if (!fut)
		return NULL;
	c->recv_fut = fut;
	Py_INCREF(fut);
	return fut;
}

// the bytes of a bytes-like object: view must be released when *held is set
int asgi_bytes_view(PyObject *ob, char **data, size_t *len, Py_buffer *view, int *held) {
	*held = 0;
	if (PyBytes_Check(ob)) {
		*data = PyBytes_AS_STRING(ob);
		*len = PyBytes_GET_SIZE(ob);
		return 0;
	}
	if (PyObject_GetBuffer(ob, view, PyBUF_SIMPLE))
		return -1;
	*held = 1;
	*data = view->buf;
	*len = view->len;
	return 0;
}

static PyObject *asgi_http_done() {
	Py_INCREF(uasgi.done);
	return uasgi.done;
}

/*
	Add the application's response headers (an iterable of name/value pairs
	of bytes) to the response being prepared, noting the ones that change
	what the server does. Returns -1 with a Python exception set.
*/
int asgi_http_add_headers(struct asgi_conn *c, PyObject *headers) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	Py_ssize_t i;

	if (headers == Py_None)
		return 0;

	PyObject *seq = PySequence_Fast(headers, "the response headers must be an iterable");
	if (!seq)
		return -1;
	for (i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
		PyObject *pair = PySequence_Fast(PySequence_Fast_GET_ITEM(seq, i), "a response header must be a (name, value) pair");
		if (!pair) {
			Py_DECREF(seq);
			return -1;
		}
		char *key = NULL, *value = NULL;
		size_t klen = 0, vlen = 0;
		Py_buffer kview, vview;
		int kheld = 0, vheld = 0;
		int failed = 1;

		if (PySequence_Fast_GET_SIZE(pair) != 2) {
			PyErr_SetString(PyExc_ValueError, "a response header must be a (name, value) pair");
		}
		else if (!asgi_bytes_view(PySequence_Fast_GET_ITEM(pair, 0), &key, &klen, &kview, &kheld) && !asgi_bytes_view(PySequence_Fast_GET_ITEM(pair, 1), &value, &vlen, &vview, &vheld)) {
			if (!klen || klen > 0xffff || vlen > 0xffff) {
				PyErr_SetString(PyExc_ValueError, "invalid response header size");
			}
			else {
				// the headers that change what the server does
				if (klen == 14 && !strncasecmp(key, "content-length", 14)) {
					c->has_content_length = 1;
					c->resp_cl = asgi_parse_length(value, vlen);
				}
				else if (klen == 17 && !strncasecmp(key, "transfer-encoding", 17)) {
					if (asgi_has_token(value, vlen, "chunked"))
						c->chunked_out = 1;
				}
				else if (klen == 10 && !strncasecmp(key, "connection", 10)) {
					c->has_connection = 1;
					if (asgi_has_token(value, vlen, "close"))
						c->keepalive = 0;
				}
				else if (klen == 4 && !strncasecmp(key, "date", 4)) {
					c->has_date = 1;
				}
				if (uwsgi_response_add_header(wsgi_req, key, klen, value, vlen)) {
					PyErr_SetString(PyExc_RuntimeError, "unable to add a response header");
				}
				else {
					failed = 0;
				}
			}
		}
		if (kheld)
			PyBuffer_Release(&kview);
		if (vheld)
			PyBuffer_Release(&vview);
		Py_DECREF(pair);
		if (failed) {
			Py_DECREF(seq);
			return -1;
		}
	}
	Py_DECREF(seq);
	return 0;
}

PyObject *asgi_http_send_start(struct asgi_conn *c, PyObject *message) {
	struct wsgi_request *wsgi_req = c->wsgi_req;

	if (c->response_started) {
		PyErr_SetString(PyExc_RuntimeError, "http.response.start has already been sent");
		return NULL;
	}

	PyObject *py_status = PyDict_GetItemWithError(message, uasgi.s_status);
	if (!py_status) {
		if (!PyErr_Occurred())
			PyErr_SetString(PyExc_RuntimeError, "http.response.start without a status");
		return NULL;
	}
	long status = PyLong_AsLong(py_status);
	if (status == -1 && PyErr_Occurred())
		return NULL;
	if (status < 100 || status > 999) {
		PyErr_SetString(PyExc_ValueError, "invalid HTTP status");
		return NULL;
	}

	uwsgi.wsgi_req = wsgi_req;
	if (uwsgi_response_prepare_headers_int(wsgi_req, status)) {
		PyErr_SetString(PyExc_RuntimeError, "unable to prepare the response headers");
		return NULL;
	}

	PyObject *headers = PyDict_GetItemWithError(message, uasgi.s_headers);
	if (!headers && PyErr_Occurred())
		return NULL;
	if (headers && asgi_http_add_headers(c, headers))
		return NULL;

	c->no_body = c->head_only || status < 200 || status == 204 || status == 304;
	c->response_started = 1;
	return asgi_http_done();
}

// complete the response head once the first body message tells how the body is framed
static int asgi_http_finish_head(struct asgi_conn *c, size_t body_len, int more_body) {
	struct wsgi_request *wsgi_req = c->wsgi_req;

	if (!c->has_content_length && !c->chunked_out && !c->no_body) {
		if (!more_body) {
			// the whole body is here
			if (uwsgi_response_add_content_length(wsgi_req, body_len))
				return -1;
		}
		else if (c->is_http && c->http11) {
			if (uwsgi_response_add_header(wsgi_req, "Transfer-Encoding", 17, "chunked", 7))
				return -1;
			c->chunked_out = 1;
		}
		else {
			// the end of the connection is the end of the body
			c->keepalive = 0;
		}
	}

	if (c->is_http) {
		if (!c->has_connection) {
			if (!c->keepalive && c->http11) {
				if (uwsgi_response_add_header(wsgi_req, "Connection", 10, "close", 5))
					return -1;
			}
			else if (c->keepalive && !c->http11) {
				if (uwsgi_response_add_header(wsgi_req, "Connection", 10, "keep-alive", 10))
					return -1;
			}
		}
		if (!c->has_date) {
			if (uwsgi_response_add_header(wsgi_req, "Date", 4, asgi_http_date(), 29))
				return -1;
		}
	}

	if (uwsgi_response_finalize_headers(wsgi_req) != UWSGI_AGAIN)
		return -1;
	return 0;
}

PyObject *asgi_http_send_body(struct asgi_conn *c, PyObject *message) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	char *data = NULL;
	size_t len = 0;
	Py_buffer view;
	int held = 0;
	int more_body = 0;
	struct iovec iov[5];
	int cnt = 0;
	char chunk_head[20];
	size_t head_len = 0, body_len = 0;
	int i;

	if (!c->response_started) {
		PyErr_SetString(PyExc_RuntimeError, "http.response.body sent before http.response.start");
		return NULL;
	}
	if (c->response_complete) {
		PyErr_SetString(PyExc_RuntimeError, "the response is already complete");
		return NULL;
	}

	PyObject *more = PyDict_GetItemWithError(message, uasgi.s_more_body);
	if (more) {
		more_body = PyObject_IsTrue(more);
		if (more_body < 0)
			return NULL;
	}
	else if (PyErr_Occurred()) {
		return NULL;
	}

	PyObject *body = PyDict_GetItemWithError(message, uasgi.s_body);
	if (body) {
		if (asgi_bytes_view(body, &data, &len, &view, &held))
			return NULL;
	}
	else if (PyErr_Occurred()) {
		return NULL;
	}

	uwsgi.wsgi_req = wsgi_req;

	if (!c->head_sent) {
		if (asgi_http_finish_head(c, len, more_body)) {
			if (held)
				PyBuffer_Release(&view);
			uwsgi_log("[asgi] unable to build the response headers\n");
			asgi_request_finish(c, 1);
			return asgi_http_done();
		}
		iov[cnt].iov_base = wsgi_req->headers->buf;
		iov[cnt].iov_len = wsgi_req->headers->pos;
		head_len = wsgi_req->headers->pos;
		cnt++;
		c->head_sent = 1;
	}

	if (!c->no_body) {
		if (c->chunked_out) {
			if (len > 0) {
				iov[cnt].iov_base = chunk_head;
				iov[cnt].iov_len = snprintf(chunk_head, sizeof(chunk_head), "%zx\r\n", len);
				cnt++;
				iov[cnt].iov_base = data;
				iov[cnt].iov_len = len;
				cnt++;
				iov[cnt].iov_base = "\r\n";
				iov[cnt].iov_len = 2;
				cnt++;
			}
			if (!more_body) {
				iov[cnt].iov_base = "0\r\n\r\n";
				iov[cnt].iov_len = 5;
				cnt++;
			}
		}
		else if (len > 0) {
			iov[cnt].iov_base = data;
			iov[cnt].iov_len = len;
			cnt++;
		}
	}

	for (i = 0; i < cnt; i++) {
		body_len += iov[i].iov_len;
	}
	body_len -= head_len;

	// the last write of a response goes out at once, with what was batched before it
	int lost = 0;
	if (cnt > 0) {
		lost = more_body ? asgi_conn_write(c, iov, cnt) : asgi_conn_writev(c, iov, cnt);
	}
	else if (!more_body) {
		lost = asgi_conn_flush(c);
	}

	if (held)
		PyBuffer_Release(&view);

	wsgi_req->headers_size += head_len;
	wsgi_req->response_size += body_len;
	wsgi_req->headers_sent = 1;

	if (lost) {
		asgi_request_finish(c, 1);
		return asgi_http_done();
	}

	if (!more_body) {
		c->response_complete = 1;
		// what is still queued ends the request when it is written
		if (asgi_buf_len(&c->out) == 0) {
			asgi_request_finish(c, 0);
		}
		return asgi_http_done();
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

	return asgi_http_done();
}

/*
	http.response.pathsend: the body of the response is the file at "path"
	(relative paths are relative to the worker's current directory). The
	file is opened here: an error (no such file...) is raised by send(),
	and the response can still become a 500 (its head is not written yet).
	send() does not wait for the file to be written: the engine owns it.
*/
PyObject *asgi_http_send_pathsend(struct asgi_conn *c, PyObject *message) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	struct stat st;
	struct iovec iov[2];
	int cnt = 0;
	char chunk_head[24];
	size_t head_len = 0, framing = 0;
	const char *tail = NULL;
	size_t tail_len = 0;
	int err = 0;

	if (!c->response_started) {
		PyErr_SetString(PyExc_RuntimeError, "http.response.pathsend sent before http.response.start");
		return NULL;
	}
	if (c->response_complete) {
		PyErr_SetString(PyExc_RuntimeError, "the response is already complete");
		return NULL;
	}

	PyObject *path = PyDict_GetItemWithError(message, uasgi.s_path);
	if (!path) {
		if (!PyErr_Occurred())
			PyErr_SetString(PyExc_RuntimeError, "http.response.pathsend without a path");
		return NULL;
	}
	PyObject *fspath = NULL;
	if (!PyUnicode_FSConverter(path, &fspath))
		return NULL;
	// O_NONBLOCK: opening a FIFO must not wait (it is refused below)
	int fd = open(PyBytes_AS_STRING(fspath), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	Py_DECREF(fspath);
	if (fd < 0)
		err = errno;
	else if (fstat(fd, &st))
		err = errno;
	else if (!S_ISREG(st.st_mode))
		err = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
	if (err) {
		if (fd > -1)
			close(fd);
		errno = err;
		PyErr_SetFromErrnoWithFilenameObject(PyExc_OSError, path);
		return NULL;
	}

	uint64_t len = st.st_size;
	if (c->has_content_length && !c->chunked_out && c->resp_cl != len) {
		if (c->resp_cl < len) {
			len = c->resp_cl;
		}
		else {
			// the body would end short: only the end of the connection can tell the client
			uwsgi_log("[asgi] %.*s: the file has %llu bytes, its Content-Length says more\n", wsgi_req->uri_len, wsgi_req->uri, (unsigned long long) len);
			c->keepalive = 0;
		}
	}

	uwsgi.wsgi_req = wsgi_req;

	// HEAD: the headers a GET would get, Content-Length included
	if (!c->head_sent && c->head_only && !c->has_content_length && !c->chunked_out && wsgi_req->status >= 200 && wsgi_req->status != 204 && wsgi_req->status != 304) {
		if (uwsgi_response_add_content_length(wsgi_req, len)) {
			close(fd);
			uwsgi_log("[asgi] unable to build the response headers\n");
			asgi_request_finish(c, 1);
			return asgi_http_done();
		}
		c->has_content_length = 1;
		c->resp_cl = len;
	}

	if (!c->head_sent) {
		if (asgi_http_finish_head(c, len, 0)) {
			close(fd);
			uwsgi_log("[asgi] unable to build the response headers\n");
			asgi_request_finish(c, 1);
			return asgi_http_done();
		}
		iov[cnt].iov_base = wsgi_req->headers->buf;
		iov[cnt].iov_len = wsgi_req->headers->pos;
		head_len = wsgi_req->headers->pos;
		cnt++;
		c->head_sent = 1;
	}

	if (c->no_body) {
		len = 0;
	}
	else if (c->chunked_out) {
		if (len > 0) {
			iov[cnt].iov_base = chunk_head;
			iov[cnt].iov_len = snprintf(chunk_head, sizeof(chunk_head), "%llx\r\n", (unsigned long long) len);
			framing += iov[cnt].iov_len;
			cnt++;
			tail = "\r\n0\r\n\r\n";
			tail_len = 7;
		}
		else {
			tail = "0\r\n\r\n";
			tail_len = 5;
		}
		framing += tail_len;
	}

	int lost;
	if (!len) {
		close(fd);
		if (tail_len) {
			iov[cnt].iov_base = (char *) tail;
			iov[cnt].iov_len = tail_len;
			cnt++;
		}
		lost = cnt ? asgi_conn_writev(c, iov, cnt) : asgi_conn_flush(c);
	}
	else {
		// the head joins the file (in one system call when the file is small)
		int i;
		for (i = 0; i < cnt; i++) {
			asgi_buf_append(&c->out, iov[i].iov_base, iov[i].iov_len);
		}
		lost = asgi_conn_send_file(c, fd, 1, 0, len, tail, tail_len);
	}

	wsgi_req->headers_size += head_len;
	wsgi_req->response_size += len + framing;
	wsgi_req->headers_sent = 1;
	c->response_complete = 1;

	if (lost) {
		asgi_request_finish(c, 1);
		return asgi_http_done();
	}
	// what is still queued (or the file) ends the request when it is written
	if (asgi_buf_len(&c->out) == 0 && !c->sending_file) {
		asgi_request_finish(c, 0);
	}
	return asgi_http_done();
}

PyObject *asgi_http_send(struct asgi_conn *c, uint64_t gen, PyObject *message) {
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

	int is_start = tlen == 19 && !memcmp(t, "http.response.start", 19);
	int is_body = tlen == 18 && !memcmp(t, "http.response.body", 18);
	int is_pathsend = tlen == 22 && !memcmp(t, "http.response.pathsend", 22);
	if (!is_start && !is_body && !is_pathsend) {
		PyErr_Format(PyExc_RuntimeError, "unsupported ASGI message type: %U", type);
		return NULL;
	}

	// the request is over or the client is gone: there is nobody to send to
	if (c->gen != gen || c->state != ASGI_ACTIVE || c->disconnected) {
		return asgi_http_done();
	}

	if (is_start) {
		return asgi_http_send_start(c, message);
	}
	if (is_pathsend) {
		return asgi_http_send_pathsend(c, message);
	}
	return asgi_http_send_body(c, message);
}

// answer in place of the application, and close the connection ("header" may be NULL)
void asgi_http_error_response(struct asgi_conn *c, int status, char *body, char *header, char *header_value) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	struct iovec iov[2];
	int cnt = 1;

	uwsgi.wsgi_req = wsgi_req;
	c->keepalive = 0;

	if (uwsgi_response_prepare_headers_int(wsgi_req, status))
		goto fail;
	if (uwsgi_response_add_header(wsgi_req, "Content-Type", 12, "text/plain; charset=utf-8", 25))
		goto fail;
	if (uwsgi_response_add_content_length(wsgi_req, strlen(body)))
		goto fail;
	if (header && uwsgi_response_add_header(wsgi_req, header, strlen(header), header_value, strlen(header_value)))
		goto fail;
	if (c->is_http && c->http11 && uwsgi_response_add_header(wsgi_req, "Connection", 10, "close", 5))
		goto fail;
	if (uwsgi_response_finalize_headers(wsgi_req) != UWSGI_AGAIN)
		goto fail;

	iov[0].iov_base = wsgi_req->headers->buf;
	iov[0].iov_len = wsgi_req->headers->pos;
	if (!c->head_only && body[0]) {
		iov[1].iov_base = body;
		iov[1].iov_len = strlen(body);
		cnt = 2;
	}
	c->response_started = 1;
	c->head_sent = 1;
	c->response_complete = 1;

	if (asgi_conn_writev(c, iov, cnt))
		goto fail;

	wsgi_req->headers_size += iov[0].iov_len;
	if (cnt == 2)
		wsgi_req->response_size += iov[1].iov_len;
	wsgi_req->headers_sent = 1;

	if (asgi_buf_len(&c->out) == 0) {
		asgi_request_finish(c, 0);
	}
	return;

fail:
	asgi_request_finish(c, 1);
}

// the application is done (or could not be started) and the response is not
static void asgi_http_incomplete(struct asgi_conn *c) {
	if (c->response_complete)
		return;
	// http.response.start alone writes nothing: it can still become a 500
	if (!c->head_sent) {
		asgi_http_error_response(c, 500, "Internal Server Error", NULL, NULL);
		return;
	}
	asgi_request_finish(c, 1);
}

// the application task has ended
void asgi_http_task_finished(struct asgi_conn *c, uint64_t gen, PyObject *task) {
	int failed = 0;

	// asking for the exception also tells asyncio that it has been handled
	PyObject *cancelled = PyObject_CallMethodNoArgs(task, uasgi.s_cancelled);
	if (!cancelled) {
		asgi_print_exception("application task");
		failed = 1;
	}
	else if (cancelled == Py_True) {
		uwsgi_log("[asgi] the application task was cancelled\n");
		failed = 1;
	}
	else {
		PyObject *exc = PyObject_CallMethodNoArgs(task, uasgi.s_exception);
		if (!exc) {
			asgi_print_exception("application task");
			failed = 1;
		}
		else if (exc != Py_None) {
			PyErr_SetObject((PyObject *) Py_TYPE(exc), exc);
			asgi_print_exception("application");
			failed = 1;
		}
		Py_XDECREF(exc);
	}
	Py_XDECREF(cancelled);

	// the request may have been finished long ago
	if (c->gen != gen || c->state != ASGI_ACTIVE)
		return;
	if (c->response_complete)
		return;

	// what the application sent before it ended still goes out
	asgi_conn_flush(c);

	if (c->ws) {
		asgi_ws_task_finished(c, failed);
		return;
	}

	if (!failed) {
		uwsgi_log("[asgi] the application returned without completing the response\n");
	}
	asgi_http_incomplete(c);
}

/*
	The request's context. The application is called, and its task runs,
	with the request in uasgi.request_var: tasks copy their context when
	they are created, so the request's task and the ones it starts know their
	request, and uwsgi.* functions (uwsgi.set_logvar()...) act on it.

	From Python 3.11 the request gets a context of its own, a copy of the
	engine's with the variable set. The application is called inside it and
	it is given to the task (Task(..., context=)), which runs in it without
	copying it again; the engine's own context is never changed. Before 3.11
	the variable is set in the engine's context and reset once the task has
	copied it.

	asgi_request_context_enter() returns the context (3.11) or the token, a
	new reference, or NULL when it failed: the request then runs without
	the variable.
*/
static PyObject *asgi_request_context_enter(PyObject *receive) {
#ifdef ASGI_TASK_CONTEXT
	PyObject *ctx = PyContext_CopyCurrent();
	if (ctx) {
		if (!PyContext_Enter(ctx)) {
			PyObject *token = PyContextVar_Set(uasgi.request_var, receive);
			if (token) {
				Py_DECREF(token);
				return ctx;
			}
			PyContext_Exit(ctx);
		}
		Py_DECREF(ctx);
	}
#else
	PyObject *token = PyContextVar_Set(uasgi.request_var, receive);
	if (token)
		return token;
#endif
	asgi_print_exception("request context");
	return NULL;
}

// back to the engine's context, with an error of the application still to be reported
static void asgi_request_context_leave(PyObject *rctx) {
	if (!rctx)
		return;
	PyObject *type, *value, *tb;
	PyErr_Fetch(&type, &value, &tb);
#ifdef ASGI_TASK_CONTEXT
	if (PyContext_Exit(rctx))
		PyErr_Clear();
#else
	if (PyContextVar_Reset(uasgi.request_var, rctx))
		PyErr_Clear();
#endif
	PyErr_Restore(type, value, tb);
}

/*
	A request llhttp or the engine's own checks refused: answered with
	status and the connection closed, without calling the application. The
	request log shows what could be read of it.
*/
static void asgi_http_refuse(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	char *buf = wsgi_req->proto_parser_buf;
	int status = c->head_status;
	const char *reason;

	switch (status) {
	case 431:
		reason = "Request Header Fields Too Large";
		break;
	case 501:
		reason = "Not Implemented";
		break;
	case 505:
		reason = "HTTP Version Not Supported";
		break;
	default:
		reason = "Bad Request";
	}

	// the log is written after proto_parser_buf is freed: copy what it shows into the vars buffer
	wsgi_req->uh->pktsize = 0;
	wsgi_req->protocol = "HTTP/1.1";
	wsgi_req->protocol_len = 8;
	if (c->method_len && c->method_len < 64) {
		uint16_t at = wsgi_req->uh->pktsize + 2 + 14 + 2;
		if (!asgi_req_var(wsgi_req, "REQUEST_METHOD", 14, buf + c->method, c->method_len)) {
			wsgi_req->method = wsgi_req->buffer + at;
			wsgi_req->method_len = c->method_len;
		}
	}
	if (c->url_len) {
		uint16_t at = wsgi_req->uh->pktsize + 2 + 11 + 2;
		size_t len = UMIN(c->url_len, 1024);
		if (!asgi_req_var(wsgi_req, "REQUEST_URI", 11, buf + c->url, len)) {
			wsgi_req->uri = wsgi_req->buffer + at;
			wsgi_req->uri_len = len;
		}
	}
	wsgi_req->remote_addr = c->remote_addr;
	wsgi_req->remote_addr_len = c->remote_addr_len;
	wsgi_req->proto_parser_remains = 0;

	c->state = ASGI_ACTIVE;
	c->deadline = 0;
	uasgi.busy++;
	c->http11 = 1;
	c->head_only = wsgi_req->method_len == 4 && !memcmp(wsgi_req->method, "HEAD", 4);
	c->body_complete = 1;
	asgi_http_error_response(c, status, (char *) reason, NULL, NULL);
}

/*
	uWSGI's static file serving (static-map, check-static...) has answered
	the request while its variables were parsed: the response went through
	the connection (asgi_conn_hook_socket), and the request is over once it
	is written. The application is not called.
*/
static void asgi_http_static(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;
	uint16_t vlen = 0;
	char *v;

	c->state = ASGI_ACTIVE;
	c->deadline = 0;
	c->is_static = 1;
	uasgi.busy++;

	c->http11 = wsgi_req->protocol_len == 8 && !memcmp(wsgi_req->protocol, "HTTP/1.1", 8);
	c->keepalive = c->is_http && c->http11;
	c->head_only = wsgi_req->method_len == 4 && !memcmp(wsgi_req->method, "HEAD", 4);
	v = uwsgi_get_var(wsgi_req, "HTTP_CONNECTION", 15, &vlen);
	if (v)
		asgi_http_connection_header(c, v, vlen);

	// a request body is not read: the connection cannot take another request after it
	if (c->is_http) {
		// unless llhttp has already parsed all of it with the head
		if (!c->body_complete)
			c->keepalive = 0;
	}
	else if (wsgi_req->post_cl > 0) {
		c->keepalive = 0;
	}
	else {
		c->body_complete = 1;
	}

	// what came along with the head is the next request
	size_t remains = wsgi_req->proto_parser_remains;
	wsgi_req->proto_parser_remains = 0;
	if (remains > 0 && c->keepalive) {
		if (asgi_buf_len(&c->carry) > 0)
			asgi_buf_prepend(&c->carry, wsgi_req->proto_parser_remains_buf, remains);
		else
			asgi_buf_append(&c->carry, wsgi_req->proto_parser_remains_buf, remains);
	}

	// a response prepared but not written (HEAD, 416): it has no body
	if (!wsgi_req->headers_sent && !wsgi_req->write_errors) {
		if (!c->head_only && uwsgi_response_add_content_length(wsgi_req, 0))
			wsgi_req->write_errors++;
		else
			uwsgi_response_write_headers_do(wsgi_req);
	}

	c->response_started = 1;
	c->head_sent = 1;
	c->response_complete = 1;

	if (c->disconnected || wsgi_req->write_errors || asgi_conn_flush(c)) {
		asgi_request_finish(c, 1);
		return;
	}
	if (asgi_buf_len(&c->out) == 0 && !c->sending_file) {
		asgi_request_finish(c, 0);
	}
}

// a request head has been parsed: serve it
void asgi_http_dispatch(struct asgi_conn *c) {
	struct wsgi_request *wsgi_req = c->wsgi_req;

	uwsgi.wsgi_req = wsgi_req;
	if (c->is_http && c->head_status) {
		asgi_http_refuse(c);
		return;
	}
	if (uwsgi_parse_vars(wsgi_req)) {
		// a static file was served: uWSGI prepared (or wrote) a response
		if (wsgi_req->headers) {
			asgi_http_static(c);
			return;
		}
		asgi_conn_drop(c);
		return;
	}

	wsgi_req->app_id = uasgi.app_id;
	uwsgi_apps[uasgi.app_id].requests++;

	c->state = ASGI_ACTIVE;
	c->deadline = 0;
	uasgi.busy++;

	c->http11 = wsgi_req->protocol_len == 8 && !memcmp(wsgi_req->protocol, "HTTP/1.1", 8);
	c->keepalive = c->is_http && c->http11;
	c->head_only = wsgi_req->method_len == 4 && !memcmp(wsgi_req->method, "HEAD", 4);

	PyObject *scope = asgi_http_scope(c);
	if (!scope) {
		asgi_print_exception("scope");
		asgi_http_incomplete(c);
		return;
	}

	if (c->ws) {
		// a handshake has no body: what follows it are frames
		c->body_chunked = 0;
		if (!c->req_ws_v13) {
			Py_DECREF(scope);
			asgi_http_error_response(c, 426, "Unsupported WebSocket version", "Sec-WebSocket-Version", "13");
			return;
		}
	}

	// the request body: llhttp frames it on HTTP sockets (body_complete is set when it ends)
	if (c->is_http) {
		c->body_chunked = (c->parser.flags & F_CHUNKED) != 0;
	}
	else {
		c->body_remaining = wsgi_req->post_cl;
		if (!c->body_remaining)
			c->body_complete = 1;
	}

	// the bytes that came along with the head: body first, then the next request
	size_t remains = wsgi_req->proto_parser_remains;
	char *remains_buf = wsgi_req->proto_parser_remains_buf;
	wsgi_req->proto_parser_remains = 0;
	if (remains > 0) {
		if (asgi_buf_len(&c->carry) > 0) {
			asgi_buf_prepend(&c->carry, remains_buf, remains);
		}
		else {
			size_t used = c->body_complete ? 0 : asgi_http_body_feed(c, remains_buf, remains);
			asgi_buf_append(&c->carry, remains_buf + used, remains - used);
		}
	}
	if (!c->body_complete && asgi_buf_len(&c->carry) > 0) {
		size_t used = asgi_http_body_feed(c, c->carry.buf + c->carry.pos, asgi_buf_len(&c->carry));
		asgi_buf_consume(&c->carry, used);
	}
	if (c->body_error) {
		Py_DECREF(scope);
		asgi_request_finish(c, 1);
		return;
	}

	uint64_t gen = c->gen;
	PyObject *receive = asgi_callable_new(c->ws ? ASGI_CB_WS_RECEIVE : ASGI_CB_RECEIVE, c);
	PyObject *send = asgi_callable_new(c->ws ? ASGI_CB_WS_SEND : ASGI_CB_SEND, c);
	if (c->ws) {
		asgi_ws_begin(c, receive);
	}
	// the request's context (see asgi_request_context_enter)
	PyObject *rctx = receive ? asgi_request_context_enter(receive) : NULL;

	PyObject *coro = NULL;
	if (receive && send) {
		PyObject *args[3] = { scope, receive, send };
		coro = PyObject_Vectorcall(uasgi.callable, args, 3, NULL);
	}
#ifdef ASGI_TASK_CONTEXT
	// a context cannot be entered twice: the task enters it to run
	asgi_request_context_leave(rctx);
#endif
	Py_DECREF(scope);
	Py_XDECREF(receive);
	Py_XDECREF(send);
	if (!coro) {
#ifndef ASGI_TASK_CONTEXT
		asgi_request_context_leave(rctx);
#endif
		Py_XDECREF(rctx);
		asgi_print_exception("application");
		if (c->gen == gen && c->state == ASGI_ACTIVE)
			asgi_http_incomplete(c);
		return;
	}

	PyObject *task;
#ifdef ASGI_TASK_CONTEXT
	// None, when the context could not be made: the task copies the engine's
	PyObject *ctx = rctx ? rctx : Py_None;
	if (uasgi.task_kwnames) {
		// run the application right now, up to its first real wait
		PyObject *args[4] = { coro, uasgi.loop, Py_True, ctx };
		task = PyObject_Vectorcall(uasgi.task_type, args, 1, uasgi.task_kwnames);
	}
	else {
		PyObject *args[2] = { coro, ctx };
		task = PyObject_Vectorcall(uasgi.create_task, args, 1, uasgi.create_task_kwnames);
	}
#else
	task = PyObject_CallOneArg(uasgi.create_task, coro);
	asgi_request_context_leave(rctx);
#endif
	Py_DECREF(coro);
	Py_XDECREF(rctx);
	if (!task) {
		asgi_print_exception("application task");
		if (c->gen == gen && c->state == ASGI_ACTIVE)
			asgi_http_incomplete(c);
		return;
	}

	PyObject *done = PyObject_CallMethodNoArgs(task, uasgi.s_done);
	if (done == Py_True) {
		asgi_http_task_finished(c, gen, task);
	}
	else if (done) {
		// the task is waiting for something: keep it alive and get told when it ends
		PyObject *cb = asgi_callable_new(ASGI_CB_TASK_DONE, c);
		if (cb) {
			((struct asgi_callable *) cb)->gen = gen;
			if (!PySet_Add(uasgi.tasks, task)) {
				PyObject *ret = PyObject_CallMethodOneArg(task, uasgi.s_add_done_callback, cb);
				Py_XDECREF(ret);
			}
			Py_DECREF(cb);
		}
	}
	if (PyErr_Occurred()) {
		asgi_print_exception("application task");
	}
	Py_XDECREF(done);
	Py_DECREF(task);
}
