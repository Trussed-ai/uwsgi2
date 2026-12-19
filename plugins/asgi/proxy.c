#include "asgi.h"

/*

	X-Forwarded-For and X-Forwarded-Proto from trusted proxies.

	The same rules as uvicorn's ProxyHeadersMiddleware, so an application
	sees the same scope under either server: when the address the server
	sees is a trusted proxy, "client" becomes the right-most address of
	X-Forwarded-For that is not a trusted proxy (or the left-most one when
	all of them are), and "scheme" follows X-Forwarded-Proto.

	The trusted proxies are --asgi-forwarded-allow-ips, else the
	FORWARDED_ALLOW_IPS environment variable (as uvicorn), else
	"127.0.0.1,::1,unix". Entries are addresses, networks (10.0.0.0/8),
	"*" for any client, "unix" for clients of unix sockets, and other
	strings, which are compared as they are.

*/

struct asgi_trusted_net {
	int family;
	uint8_t addr[16];
	int bits;
};

static struct asgi_trusted_net *asgi_nets;
static int asgi_nets_cnt;
static struct uwsgi_string_list *asgi_literals;
static int asgi_trust_all;
static int asgi_trust_unix;

static char *asgi_trim(char *s, size_t *len) {
	while (*len > 0 && (s[0] == ' ' || s[0] == '\t')) {
		s++;
		(*len)--;
	}
	while (*len > 0 && (s[*len - 1] == ' ' || s[*len - 1] == '\t')) {
		(*len)--;
	}
	return s;
}

// an address in text form: its family and bytes, or 0
static int asgi_parse_ip(const char *s, size_t len, uint8_t *addr) {
	char buf[INET6_ADDRSTRLEN + 1];
	if (len == 0 || len >= sizeof(buf))
		return 0;
	memcpy(buf, s, len);
	buf[len] = 0;
	if (inet_pton(AF_INET, buf, addr) == 1)
		return AF_INET;
	if (inet_pton(AF_INET6, buf, addr) == 1)
		return AF_INET6;
	return 0;
}

static int asgi_net_contains(struct asgi_trusted_net *net, int family, uint8_t *addr) {
	if (net->family != family)
		return 0;
	int full = net->bits / 8;
	int rest = net->bits % 8;
	if (memcmp(net->addr, addr, full))
		return 0;
	if (rest) {
		uint8_t mask = (uint8_t) (0xff << (8 - rest));
		if ((net->addr[full] & mask) != (addr[full] & mask))
			return 0;
	}
	return 1;
}

static void asgi_trust_add(char *item, size_t len) {
	uint8_t addr[16];
	int family;
	int bits = -1;

	if (len == 1 && item[0] == '*') {
		asgi_trust_all = 1;
		return;
	}
	if (len == 4 && !memcmp(item, "unix", 4)) {
		asgi_trust_unix = 1;
		return;
	}

	char *slash = memchr(item, '/', len);
	if (slash) {
		char *end = NULL;
		long value = strtol(slash + 1, &end, 10);
		if (end == item + len && end > slash + 1 && value >= 0) {
			bits = value;
			family = asgi_parse_ip(item, slash - item, addr);
		}
		else {
			family = 0;
		}
	}
	else {
		family = asgi_parse_ip(item, len, addr);
	}

	if (family && (bits <= (family == AF_INET ? 32 : 128))) {
		asgi_nets = realloc(asgi_nets, sizeof(struct asgi_trusted_net) * (asgi_nets_cnt + 1));
		if (!asgi_nets) {
			uwsgi_error("asgi_trust_add()/realloc()");
			exit(1);
		}
		struct asgi_trusted_net *net = &asgi_nets[asgi_nets_cnt++];
		net->family = family;
		memcpy(net->addr, addr, 16);
		net->bits = bits < 0 ? (family == AF_INET ? 32 : 128) : bits;
		return;
	}

	// not an address: compared as it is
	uwsgi_string_new_list(&asgi_literals, uwsgi_concat2n(item, len, "", 0));
}

void asgi_proxy_init() {
	if (uasgi.no_proxy_headers)
		return;

	char *list = uasgi.forwarded_allow_ips;
	if (!list)
		list = getenv("FORWARDED_ALLOW_IPS");
	if (!list)
		list = "127.0.0.1,::1,unix";

	char *ptr = list;
	while (*ptr) {
		char *comma = strchr(ptr, ',');
		size_t len = comma ? (size_t) (comma - ptr) : strlen(ptr);
		char *item = asgi_trim(ptr, &len);
		if (len > 0)
			asgi_trust_add(item, len);
		if (!comma)
			break;
		ptr = comma + 1;
	}

	uasgi.proxy_headers = asgi_trust_all || asgi_trust_unix || asgi_nets_cnt > 0 || asgi_literals;
	if (uwsgi.mywid == 1) {
		if (uasgi.proxy_headers)
			uwsgi_log("[asgi] X-Forwarded-For and X-Forwarded-Proto are trusted from: %s\n", list);
		else
			uwsgi_log("[asgi] no trusted proxy: X-Forwarded-For and X-Forwarded-Proto are ignored\n");
	}
}

// is a host (an address in text form, or anything else) a trusted proxy?
int asgi_proxy_trusted(const char *host, size_t len) {
	uint8_t addr[16];
	int i;

	if (asgi_trust_all)
		return 1;
	if (len == 0)
		return 0;

	int family = asgi_parse_ip(host, len, addr);
	if (family) {
		for (i = 0; i < asgi_nets_cnt; i++) {
			if (asgi_net_contains(&asgi_nets[i], family, addr))
				return 1;
		}
		return 0;
	}

	struct uwsgi_string_list *usl;
	uwsgi_foreach(usl, asgi_literals) {
		if (usl->len == len && !memcmp(usl->value, host, len))
			return 1;
	}
	return 0;
}

// a client of a unix socket: there is no address to check
int asgi_proxy_trusted_unix() {
	return asgi_trust_all || asgi_trust_unix;
}

/*
	An entry of X-Forwarded-For: "host", "host:port", "[v6]" or "[v6]:port".
	What does not parse is the host itself, without a port.
*/
static void asgi_host_port(char *value, size_t len, char **host, size_t *host_len, long *port) {
	size_t i;
	*host = value;
	*host_len = len;
	*port = 0;

	if (len > 0 && value[0] == '[') {
		char *end = memchr(value, ']', len);
		if (!end)
			return;
		char *rest = end + 1;
		size_t rest_len = len - (rest - value);
		if (rest_len > 0 && rest[0] != ':')
			return;
		*host = value + 1;
		*host_len = end - (value + 1);
		if (rest_len > 1) {
			char *num_end = NULL;
			long num = strtol(rest + 1, &num_end, 10);
			if (num_end == rest + rest_len && isdigit((int) rest[1]))
				*port = num;
		}
		return;
	}

	char *colon = NULL;
	for (i = 0; i < len; i++) {
		if (value[i] == ':') {
			// more than one colon: a bare IPv6 address (or junk)
			if (colon)
				return;
			colon = value + i;
		}
	}
	if (!colon)
		return;
	char *num_end = NULL;
	long num = strtol(colon + 1, &num_end, 10);
	if (num_end != value + len || num_end == colon + 1 || !isdigit((int) colon[1]))
		return;
	*host_len = colon - value;
	*port = num;
}

/*
	The client according to X-Forwarded-For: the right-most entry that is not
	a trusted proxy, or the left-most one when they all are. Returns 0 when
	it has no usable host.
*/
int asgi_proxy_client(char *xff, size_t len, char **host, size_t *host_len, long *port) {
	char *end = xff + len;
	char *item_end = end;

	if (!asgi_trust_all) {
		// each proxy appends to the list: check it from the end
		for (;;) {
			char *item_start = item_end;
			while (item_start > xff && item_start[-1] != ',')
				item_start--;
			size_t item_len = item_end - item_start;
			char *item = asgi_trim(item_start, &item_len);
			asgi_host_port(item, item_len, host, host_len, port);
			if (!asgi_proxy_trusted(*host, *host_len))
				return *host_len > 0;
			if (item_start == xff)
				break;
			item_end = item_start - 1;
		}
	}

	// the left-most entry
	char *first_end = memchr(xff, ',', len);
	size_t first_len = first_end ? (size_t) (first_end - xff) : len;
	char *first = asgi_trim(xff, &first_len);
	asgi_host_port(first, first_len, host, host_len, port);
	return *host_len > 0;
}

/*
	The scheme according to X-Forwarded-Proto, NULL when it says nothing
	usable. Repeated headers have been merged: the last one wins.
*/
PyObject *asgi_proxy_scheme(char *xfp, size_t len, int websocket) {
	char *comma = NULL;
	size_t i;
	for (i = 0; i < len; i++) {
		if (xfp[i] == ',')
			comma = xfp + i;
	}
	if (comma) {
		len -= (comma + 1) - xfp;
		xfp = comma + 1;
	}
	char *value = asgi_trim(xfp, &len);

	if (len == 4 && !memcmp(value, "http", 4))
		return websocket ? uasgi.s_ws : uasgi.s_http;
	if (len == 5 && !memcmp(value, "https", 5))
		return websocket ? uasgi.s_wss : uasgi.s_https;
	if (len == 2 && !memcmp(value, "ws", 2))
		return uasgi.s_ws;
	if (len == 3 && !memcmp(value, "wss", 3))
		return uasgi.s_wss;
	return NULL;
}
