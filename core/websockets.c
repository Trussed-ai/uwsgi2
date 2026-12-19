#include "uwsgi.h"

/*

        uWSGI websockets functions

	sponsored by 20Tab S.r.l. <info@20tab.com>

*/

extern struct uwsgi_server uwsgi;

#define REQ_DATA wsgi_req->method_len, wsgi_req->method, wsgi_req->uri_len, wsgi_req->uri, wsgi_req->remote_addr_len, wsgi_req->remote_addr 

/*

	The websocket codec: frames in, events out, and the other way round.

	It does no I/O and keeps its state in a struct uwsgi_websocket_decoder,
	one per connection, so it serves both the blocking API below
	(uwsgi_websocket_recv() and friends) and loop engines that read and
	write on their own.

*/

void uwsgi_websocket_decoder_init(struct uwsgi_websocket_decoder *wd, uint64_t max_size, int flags) {
	struct uwsgi_buffer *message = wd->message;
	memset(wd, 0, sizeof(struct uwsgi_websocket_decoder));
	wd->max_size = max_size;
	wd->flags = flags;
	wd->head_need = 2;
	// keep a reasonably sized buffer for the next connection
	if (message) {
		if (message->len > 256 * 1024) {
			uwsgi_buffer_destroy(message);
		}
		else {
			message->pos = 0;
			wd->message = message;
		}
	}
}

void uwsgi_websocket_decoder_free(struct uwsgi_websocket_decoder *wd) {
	if (wd->message) {
		uwsgi_buffer_destroy(wd->message);
		wd->message = NULL;
	}
}

int uwsgi_websocket_utf8_valid(char *buf, size_t len) {
	unsigned char *s = (unsigned char *) buf;
	size_t i = 0;
	while (i < len) {
		unsigned char c = s[i];
		if (c < 0x80) {
			i++;
		}
		else if (c >= 0xC2 && c <= 0xDF) {
			if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80) return 0;
			i += 2;
		}
		else if (c >= 0xE0 && c <= 0xEF) {
			if (i + 2 >= len || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80) return 0;
			// overlong forms and surrogates
			if (c == 0xE0 && s[i + 1] < 0xA0) return 0;
			if (c == 0xED && s[i + 1] > 0x9F) return 0;
			i += 3;
		}
		else if (c >= 0xF0 && c <= 0xF4) {
			if (i + 3 >= len || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80 || (s[i + 3] & 0xC0) != 0x80) return 0;
			// overlong forms and code points over U+10FFFF
			if (c == 0xF0 && s[i + 1] < 0x90) return 0;
			if (c == 0xF4 && s[i + 1] > 0x8F) return 0;
			i += 4;
		}
		else {
			return 0;
		}
	}
	return 1;
}

// the status codes an endpoint may send in a close frame (RFC 6455 7.4)
int uwsgi_websocket_close_code_valid(uint16_t code) {
	if (code >= 1000 && code <= 1003) return 1;
	if (code >= 1007 && code <= 1014) return 1;
	if (code >= 3000 && code <= 4999) return 1;
	return 0;
}

// copy a piece of payload that starts "pos" bytes into its frame, removing the mask
static void uwsgi_websocket_unmask(char *dst, char *src, size_t len, uint8_t *mask, uint64_t pos) {
	size_t i = 0;
	if (len >= 16) {
		uint8_t rotated[8];
		uint64_t mask64, word;
		for (i = 0; i < 8; i++) {
			rotated[i] = mask[(pos + i) & 3];
		}
		memcpy(&mask64, rotated, 8);
		for (i = 0; i + 8 <= len; i += 8) {
			memcpy(&word, src + i, 8);
			word ^= mask64;
			memcpy(dst + i, &word, 8);
		}
	}
	for (; i < len; i++) {
		dst[i] = src[i] ^ mask[(pos + i) & 3];
	}
}

static size_t uwsgi_websocket_decode_error(struct uwsgi_websocket_decoder *wd, struct uwsgi_websocket_event *ev, uint16_t code, size_t used) {
	wd->failed = code;
	ev->type = UWSGI_WEBSOCKET_ERROR;
	ev->buf = NULL;
	ev->len = 0;
	ev->code = code;
	return used;
}

/*
	Decode the bytes received from the peer. Returns how many of them have
	been used and fills "ev" with at most one event: call it again with the
	rest until everything is used and the event is UWSGI_WEBSOCKET_NONE.

	Messages are complete (fragments are put together) and the memory of an
	event belongs to the decoder: it is valid until the next call.

	UWSGI_WEBSOCKET_ERROR means the peer broke the protocol: ev->code is the
	status to close the connection with, and the decoder is of no use anymore.
*/
size_t uwsgi_websocket_decode(struct uwsgi_websocket_decoder *wd, char *buf, size_t len, struct uwsgi_websocket_event *ev) {
	size_t used = 0;

	ev->type = UWSGI_WEBSOCKET_NONE;
	ev->buf = NULL;
	ev->len = 0;
	ev->code = 0;

	if (wd->failed) {
		return uwsgi_websocket_decode_error(wd, ev, wd->failed, 0);
	}

	// the message of the previous event has been dealt with
	if (wd->message_done) {
		wd->message_done = 0;
		wd->message_opcode = 0;
		if (wd->message) {
			wd->message->pos = 0;
		}
	}

	while (used < len) {

		if (!wd->in_payload) {
			size_t n = UMIN(len - used, (size_t) (wd->head_need - wd->head_len));
			memcpy(wd->head + wd->head_len, buf + used, n);
			wd->head_len += n;
			used += n;
			if (wd->head_len < wd->head_need) break;

			uint8_t size7 = wd->head[1] & 0x7f;
			if (wd->head_len == 2) {
				// the first two bytes tell how long the header is
				uint8_t need = 2 + (size7 == 126 ? 2 : (size7 == 127 ? 8 : 0)) + ((wd->head[1] & 0x80) ? 4 : 0);
				if (need > 2) {
					wd->head_need = need;
					continue;
				}
			}

			wd->fin = wd->head[0] >> 7;
			wd->opcode = wd->head[0] & 0x0f;
			wd->masked = wd->head[1] >> 7;
			uint8_t *ptr = wd->head + 2;
			if (size7 == 126) {
				wd->frame_size = uwsgi_be16((char *) ptr);
				ptr += 2;
			}
			else if (size7 == 127) {
				wd->frame_size = uwsgi_be64((char *) ptr);
				ptr += 8;
			}
			else {
				wd->frame_size = size7;
			}
			if (wd->masked) {
				memcpy(wd->mask, ptr, 4);
			}
			wd->head_len = 0;
			wd->head_need = 2;

			// no extension is ever negotiated, so the reserved bits must be clear
			if (wd->head[0] & 0x70) {
				return uwsgi_websocket_decode_error(wd, ev, 1002, used);
			}
			if (!wd->masked && (wd->flags & UWSGI_WEBSOCKET_REQUIRE_MASK)) {
				return uwsgi_websocket_decode_error(wd, ev, 1002, used);
			}

			if (wd->opcode >= 0x8) {
				// control frames: known, short and never fragmented
				if (wd->opcode > 0xA || !wd->fin || wd->frame_size > 125) {
					return uwsgi_websocket_decode_error(wd, ev, 1002, used);
				}
			}
			else {
				if (wd->opcode > 0x2) {
					return uwsgi_websocket_decode_error(wd, ev, 1002, used);
				}
				// a continuation needs a message to continue, a new message must not interrupt one
				if (wd->opcode == 0 ? !wd->message_opcode : wd->message_opcode) {
					return uwsgi_websocket_decode_error(wd, ev, 1002, used);
				}
				if (wd->opcode) {
					wd->message_opcode = wd->opcode;
				}
				if (!wd->message) {
					wd->message = uwsgi_buffer_new(uwsgi.page_size);
				}
				// the limit is for the whole message, whatever the number of its frames
				if (wd->frame_size >> 63 || (wd->max_size > 0 && wd->message->pos + wd->frame_size > wd->max_size)) {
					return uwsgi_websocket_decode_error(wd, ev, 1009, used);
				}
			}

			wd->in_payload = 1;
			wd->frame_pos = 0;
		}

		if (wd->frame_pos < wd->frame_size) {
			size_t n = UMIN((uint64_t) (len - used), wd->frame_size - wd->frame_pos);
			// the header may have used up the input
			if (!n) break;
			char *dst;
			if (wd->opcode >= 0x8) {
				dst = wd->control + wd->frame_pos;
			}
			else {
				struct uwsgi_buffer *ub = wd->message;
				if (ub->len - ub->pos < n) {
					// grow geometrically: a big message comes in many pieces
					if (uwsgi_buffer_ensure(ub, UMAX(n, ub->len))) {
						return uwsgi_websocket_decode_error(wd, ev, 1011, used);
					}
				}
				dst = ub->buf + ub->pos;
				ub->pos += n;
			}
			if (wd->masked) {
				uwsgi_websocket_unmask(dst, buf + used, n, wd->mask, wd->frame_pos);
			}
			else {
				memcpy(dst, buf + used, n);
			}
			wd->frame_pos += n;
			used += n;
			if (wd->frame_pos < wd->frame_size) break;
		}

		// the frame is complete
		wd->in_payload = 0;

		if (wd->opcode >= 0x8) {
			ev->type = wd->opcode;
			ev->buf = wd->control;
			ev->len = wd->frame_size;
			if (wd->opcode == UWSGI_WEBSOCKET_CLOSE) {
				if (ev->len == 0) {
					// "no status code was actually present"
					ev->code = 1005;
				}
				else {
					if (ev->len == 1) {
						return uwsgi_websocket_decode_error(wd, ev, 1002, used);
					}
					ev->code = uwsgi_be16(wd->control);
					ev->buf += 2;
					ev->len -= 2;
					if (!uwsgi_websocket_close_code_valid(ev->code)) {
						return uwsgi_websocket_decode_error(wd, ev, 1002, used);
					}
					if (!uwsgi_websocket_utf8_valid(ev->buf, ev->len)) {
						return uwsgi_websocket_decode_error(wd, ev, 1007, used);
					}
				}
			}
			return used;
		}

		if (wd->fin) {
			if (wd->message_opcode == UWSGI_WEBSOCKET_TEXT && (wd->flags & UWSGI_WEBSOCKET_VALIDATE_TEXT)) {
				if (!uwsgi_websocket_utf8_valid(wd->message->buf, wd->message->pos)) {
					return uwsgi_websocket_decode_error(wd, ev, 1007, used);
				}
			}
			ev->type = wd->message_opcode;
			ev->buf = wd->message->buf;
			ev->len = wd->message->pos;
			wd->message_done = 1;
			return used;
		}
		// a fragment: its payload waits in wd->message for the rest
	}

	return used;
}

/*
	Write the header of an unmasked (server to client) frame that carries
	the whole message. "dst" needs 10 bytes, the header length is returned.
*/
size_t uwsgi_websocket_frame_head(char *dst, uint8_t opcode, uint64_t len) {
	int i;
	dst[0] = 0x80 | opcode;
	if (len < 126) {
		dst[1] = len;
		return 2;
	}
	if (len <= 0xffff) {
		dst[1] = 126;
		dst[2] = (len >> 8) & 0xff;
		dst[3] = len & 0xff;
		return 4;
	}
	dst[1] = 127;
	for (i = 0; i < 8; i++) {
		dst[2 + i] = (len >> (56 - (8 * i))) & 0xff;
	}
	return 10;
}

/*
	Write a close frame. "dst" needs 127 bytes, the frame length is returned.
	The codes 0 and 1005 ("no status") make a close frame without a status;
	a reason that does not fit is cut at a character boundary.
*/
size_t uwsgi_websocket_close_frame(char *dst, uint16_t code, char *reason, size_t reason_len) {
	dst[0] = 0x88;
	if (code == 0 || code == 1005) {
		dst[1] = 0;
		return 2;
	}
	if (reason_len > 123) {
		reason_len = 123;
		while (reason_len > 0 && (reason[reason_len] & 0xC0) == 0x80) {
			reason_len--;
		}
	}
	dst[1] = 2 + reason_len;
	dst[2] = (code >> 8) & 0xff;
	dst[3] = code & 0xff;
	if (reason_len) {
		memcpy(dst + 4, reason, reason_len);
	}
	return 4 + reason_len;
}

// SHA-1 of a short message, so the handshake does not need a crypto library
static void uwsgi_websocket_sha1(char *data, size_t len, uint8_t *digest) {
	uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
	uint8_t block[64];
	uint32_t w[80];
	size_t total = ((len + 8) / 64 + 1) * 64;
	size_t off;
	int i;

	for (off = 0; off < total; off += 64) {
		// the message, a 0x80 byte, zeroes, and the length in bits in the last 8 bytes
		for (i = 0; i < 64; i++) {
			size_t pos = off + i;
			if (pos < len) block[i] = (uint8_t) data[pos];
			else if (pos == len) block[i] = 0x80;
			else if (pos >= total - 8) block[i] = (((uint64_t) len * 8) >> (8 * (total - 1 - pos))) & 0xff;
			else block[i] = 0;
		}
		for (i = 0; i < 16; i++) {
			w[i] = ((uint32_t) block[i * 4] << 24) | ((uint32_t) block[i * 4 + 1] << 16) | ((uint32_t) block[i * 4 + 2] << 8) | block[i * 4 + 3];
		}
		for (i = 16; i < 80; i++) {
			uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
			w[i] = (x << 1) | (x >> 31);
		}
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
		for (i = 0; i < 80; i++) {
			uint32_t f, k;
			if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
			else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
			else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
			else { f = b ^ c ^ d; k = 0xCA62C1D6; }
			uint32_t t = ((a << 5) | (a >> 27)) + f + e + k + w[i];
			e = d;
			d = c;
			c = (b << 30) | (b >> 2);
			b = a;
			a = t;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
	}

	for (i = 0; i < 5; i++) {
		digest[i * 4] = h[i] >> 24;
		digest[i * 4 + 1] = (h[i] >> 16) & 0xff;
		digest[i * 4 + 2] = (h[i] >> 8) & 0xff;
		digest[i * 4 + 3] = h[i] & 0xff;
	}
}

/*
	The Sec-WebSocket-Accept value for a Sec-WebSocket-Key: 28 characters
	written to "dst". Returns -1 when the key cannot be one.
*/
int uwsgi_websocket_accept_key(char *key, size_t key_len, char *dst) {
	char buf[128 + 36];
	uint8_t digest[20];

	if (key_len == 0 || key_len > 128) return -1;
	memcpy(buf, key, key_len);
	memcpy(buf + key_len, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 36);
	uwsgi_websocket_sha1(buf, key_len + 36, digest);

	size_t b64_len = 0;
	char *b64 = uwsgi_base64_encode((char *) digest, 20, &b64_len);
	if (!b64) return -1;
	if (b64_len != 28) {
		free(b64);
		return -1;
	}
	memcpy(dst, b64, 28);
	free(b64);
	return 0;
}

/*

	The blocking API: it reads and writes the request's socket itself and
	waits through the wait hooks.

*/

static struct uwsgi_buffer *uwsgi_websocket_message(struct wsgi_request *wsgi_req, char *msg, size_t len, uint8_t opcode) {
	struct uwsgi_buffer *ub = wsgi_req->websocket_send_buf;
	if (!ub) {
		wsgi_req->websocket_send_buf = uwsgi_buffer_new(10 + len);
		ub = wsgi_req->websocket_send_buf;
	}
	else {
		// reset the buffer
		ub->pos = 0;
	}
	if (uwsgi_buffer_u8(ub, opcode)) goto error;
	if (len < 126) {
		if (uwsgi_buffer_u8(ub, len)) goto error;
	}
	else if (len <= (uint16_t) 0xffff) {
		if (uwsgi_buffer_u8(ub, 126)) goto error;
		if (uwsgi_buffer_u16be(ub, len)) goto error;
	}
	else {
		if (uwsgi_buffer_u8(ub, 127)) goto error;
                if (uwsgi_buffer_u64be(ub, len)) goto error;
	}

	if (uwsgi_buffer_append(ub, msg, len)) goto error;
	return ub;

error:
	return NULL;
}

static int uwsgi_websockets_ping(struct wsgi_request *wsgi_req) {
        if (uwsgi_response_write_body_do(wsgi_req, uwsgi.websockets_ping->buf, uwsgi.websockets_ping->pos)) {
		return -1;
	}
	wsgi_req->websocket_last_ping = uwsgi_now();
        return 0;
}

static int uwsgi_websockets_check_pingpong(struct wsgi_request *wsgi_req) {
	time_t now = uwsgi_now();
	// first round
	if (wsgi_req->websocket_last_ping == 0) {
		return uwsgi_websockets_ping(wsgi_req);
	}
	// pong not received ?
	if (wsgi_req->websocket_last_pong < wsgi_req->websocket_last_ping) {
		if (now - wsgi_req->websocket_last_ping > uwsgi.websockets_pong_tolerance) {
                                uwsgi_log("[uwsgi-websocket] \"%.*s %.*s\" (%.*s) no PONG received in %d seconds !!!\n", REQ_DATA, uwsgi.websockets_pong_tolerance);
				return -1;
		}
		return 0;
	}
	// pong received, send another ping
        if (now - wsgi_req->websocket_last_ping >= uwsgi.websockets_ping_freq) {
                return uwsgi_websockets_ping(wsgi_req);
	}
	return 0;
}

static int uwsgi_websocket_send_do(struct wsgi_request *wsgi_req, char *msg, size_t len, uint8_t opcode) {
	struct uwsgi_buffer *ub = uwsgi_websocket_message(wsgi_req, msg, len, opcode);
	if (!ub) return -1;

	return uwsgi_response_write_body_do(wsgi_req, ub->buf, ub->pos);
}

static int uwsgi_websocket_send_from_sharedarea_do(struct wsgi_request *wsgi_req, int id, uint64_t pos, uint64_t len, uint8_t opcode) {
	struct uwsgi_sharedarea *sa = uwsgi_sharedarea_get_by_id(id, pos);
	if (!sa) return -1;
	if (!len) {
		len = sa->honour_used ? sa->used-pos : ((sa->max_pos+1)-pos);
	}
	uwsgi_rlock(sa->lock);
	sa->hits++;
        struct uwsgi_buffer *ub = uwsgi_websocket_message(wsgi_req, sa->area, len, opcode);
	uwsgi_rwunlock(sa->lock);
        if (!ub) return -1;

        return uwsgi_response_write_body_do(wsgi_req, ub->buf, ub->pos);
}

int uwsgi_websocket_send(struct wsgi_request *wsgi_req, char *msg, size_t len) {
	if (wsgi_req->websocket_closed) {
                return -1;
        }
	ssize_t ret = uwsgi_websocket_send_do(wsgi_req, msg, len, 0x81);
	if (ret < 0) {
		wsgi_req->websocket_closed = 1;
	}
	return ret;
}

int uwsgi_websocket_send_from_sharedarea(struct wsgi_request *wsgi_req, int id, uint64_t pos, uint64_t len) {
        if (wsgi_req->websocket_closed) {
                return -1;
        }
        ssize_t ret = uwsgi_websocket_send_from_sharedarea_do(wsgi_req, id, pos, len, 0x81);
        if (ret < 0) {
                wsgi_req->websocket_closed = 1;
        }
        return ret;
}

int uwsgi_websocket_send_binary(struct wsgi_request *wsgi_req, char *msg, size_t len) {
        if (wsgi_req->websocket_closed) {
                return -1;
        }
        ssize_t ret = uwsgi_websocket_send_do(wsgi_req, msg, len, 0x82);
        if (ret < 0) {
                wsgi_req->websocket_closed = 1;
        }
        return ret;
}

int uwsgi_websocket_send_binary_from_sharedarea(struct wsgi_request *wsgi_req, int id, uint64_t pos, uint64_t len) {
        if (wsgi_req->websocket_closed) {
                return -1;
        }
        ssize_t ret = uwsgi_websocket_send_from_sharedarea_do(wsgi_req, id, pos, len, 0x82);
        if (ret < 0) {
                wsgi_req->websocket_closed = 1;
        }
        return ret;
}

static ssize_t uwsgi_websockets_recv_pkt(struct wsgi_request *wsgi_req, int nb) {

	int ret = -1;

	for(;;) {
		ssize_t rlen = wsgi_req->socket->proto_read_body(wsgi_req, wsgi_req->websocket_buf->buf + wsgi_req->websocket_buf->pos, wsgi_req->websocket_buf->len - wsgi_req->websocket_buf->pos);
		if (rlen > 0) return rlen;
		if (rlen == 0) return -1;
		if (rlen < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS) {
				if (nb) {
					if (uwsgi_websockets_check_pingpong(wsgi_req)) {
						return -1;
					}
					return 0;
				}
                                goto wait;
                        }
                        uwsgi_req_error("uwsgi_websockets_recv_pkt()");
                        return -1;
                }

wait:
                ret = uwsgi.wait_read_hook(wsgi_req->fd, uwsgi.websockets_ping_freq);
                if (ret > 0) {
			rlen = wsgi_req->socket->proto_read_body(wsgi_req, wsgi_req->websocket_buf->buf + wsgi_req->websocket_buf->pos, wsgi_req->websocket_buf->len - wsgi_req->websocket_buf->pos);
			if (rlen > 0) return rlen;
			if (rlen <= 0) return -1;
		}
                if (ret < 0) {
                        uwsgi_req_error("uwsgi_websockets_recv_pkt()");
			return -1;
                }
		// send unsolicited pong
		if (uwsgi_websockets_check_pingpong(wsgi_req)) {
			return -1;
		}
	}

        return -1;
}


// answer a close (or a protocol error) with a close frame carrying the status
static void uwsgi_websockets_close_with(struct wsgi_request *wsgi_req, uint16_t code) {
	char frame[127];
	size_t len = uwsgi_websocket_close_frame(frame, code, NULL, 0);
	uwsgi_response_write_body_do(wsgi_req, frame, len);
}

static struct uwsgi_buffer *uwsgi_websocket_recv_do(struct wsgi_request *wsgi_req, int nb) {
	if (!wsgi_req->websocket_buf) {
		// what has been read from the socket: the decoder is at websocket_in_pos.
		// Both are destroyed at the end of the request
		wsgi_req->websocket_buf = uwsgi_buffer_new(uwsgi.page_size * 4);
		wsgi_req->websocket_decoder = uwsgi_calloc(sizeof(struct uwsgi_websocket_decoder));
		uwsgi_websocket_decoder_init(wsgi_req->websocket_decoder, uwsgi.websockets_max_size * 1024, UWSGI_WEBSOCKET_VALIDATE_TEXT);
	}

	struct uwsgi_buffer *in = wsgi_req->websocket_buf;

	for(;;) {
		while (wsgi_req->websocket_in_pos < in->pos) {
			struct uwsgi_websocket_event ev;
			wsgi_req->websocket_in_pos += uwsgi_websocket_decode(wsgi_req->websocket_decoder, in->buf + wsgi_req->websocket_in_pos, in->pos - wsgi_req->websocket_in_pos, &ev);
			switch(ev.type) {
				case UWSGI_WEBSOCKET_TEXT:
				case UWSGI_WEBSOCKET_BINARY: {
					// the whole message, whatever the number of its frames
					wsgi_req->websocket_opcode = ev.type;
					struct uwsgi_buffer *ub = uwsgi_buffer_new(ev.len);
					if (uwsgi_buffer_append(ub, ev.buf, ev.len)) {
						uwsgi_buffer_destroy(ub);
						return NULL;
					}
					return ub;
				}
				case UWSGI_WEBSOCKET_PING:
					// a pong carries the payload of its ping
					if (uwsgi_websocket_send_do(wsgi_req, ev.buf, ev.len, 0x8A)) {
						return NULL;
					}
					break;
				case UWSGI_WEBSOCKET_PONG:
					wsgi_req->websocket_last_pong = uwsgi_now();
					break;
				case UWSGI_WEBSOCKET_CLOSE:
					uwsgi_websockets_close_with(wsgi_req, ev.code);
					return NULL;
				case UWSGI_WEBSOCKET_ERROR:
					uwsgi_log("[uwsgi-websocket] \"%.*s %.*s\" (%.*s) protocol error, closing with status %d\n", REQ_DATA, (int) ev.code);
					uwsgi_websockets_close_with(wsgi_req, ev.code);
					return NULL;
				default:
					break;
			}
		}

		// everything read so far has been decoded: read more
		in->pos = 0;
		wsgi_req->websocket_in_pos = 0;
		ssize_t len = uwsgi_websockets_recv_pkt(wsgi_req, nb);
		if (len <= 0) {
			if (nb == 1 && len == 0) {
				// return an empty buffer to signal blocking event
				return uwsgi_buffer_new(0);
			}
			return NULL;
		}
		in->pos += len;
	}

	return NULL;
}

struct uwsgi_buffer *uwsgi_websocket_recv(struct wsgi_request *wsgi_req) {
	if (wsgi_req->websocket_closed) {
		return NULL;
	}
	struct uwsgi_buffer *ub = uwsgi_websocket_recv_do(wsgi_req, 0);
	if (!ub) {
		wsgi_req->websocket_closed = 1;
	}
	return ub;
}

struct uwsgi_buffer *uwsgi_websocket_recv_nb(struct wsgi_request *wsgi_req) {
        if (wsgi_req->websocket_closed) {
                return NULL;
        }
        struct uwsgi_buffer *ub = uwsgi_websocket_recv_do(wsgi_req, 1);
        if (!ub) {
                wsgi_req->websocket_closed = 1;
        }
        return ub;
}



ssize_t uwsgi_websockets_simple_send(struct wsgi_request *wsgi_req, struct uwsgi_buffer *ub) {
	ssize_t len = wsgi_req->socket->proto_write(wsgi_req, ub->buf, ub->pos);
	if (wsgi_req->write_errors > 0) {
		return -1;
	}
	return len;
}

int uwsgi_websocket_handshake(struct wsgi_request *wsgi_req, char *key, uint16_t key_len, char *origin, uint16_t origin_len, char *proto, uint16_t proto_len) {
	char accept[28];

	if (!key_len) {
		key = wsgi_req->http_sec_websocket_key;
		key_len = wsgi_req->http_sec_websocket_key_len;
	}
	if (uwsgi_websocket_accept_key(key, key_len, accept)) return -1;

	if (uwsgi_response_prepare_headers(wsgi_req, "101 Switching Protocols", 23)) return -1;
	if (uwsgi_response_add_header(wsgi_req, "Upgrade", 7, "websocket", 9)) return -1;
	if (uwsgi_response_add_header(wsgi_req, "Connection", 10, "Upgrade", 7)) return -1;

	// Sec-WebSocket-Origin belongs to the drafts that preceded RFC 6455: only on request
	if (origin_len > 0) {
		if (uwsgi_response_add_header(wsgi_req, "Sec-WebSocket-Origin", 20, origin, origin_len)) return -1;
	}

	// the server selects one subprotocol: the given one, or the first the client offers
	if (!proto_len && wsgi_req->http_sec_websocket_protocol_len > 0) {
		proto = wsgi_req->http_sec_websocket_protocol;
		proto_len = wsgi_req->http_sec_websocket_protocol_len;
		while (proto_len > 0 && (proto[0] == ' ' || proto[0] == '\t')) {
			proto++;
			proto_len--;
		}
		char *comma = memchr(proto, ',', proto_len);
		if (comma) {
			proto_len = comma - proto;
		}
		while (proto_len > 0 && (proto[proto_len - 1] == ' ' || proto[proto_len - 1] == '\t')) {
			proto_len--;
		}
	}
	if (proto_len > 0) {
		if (uwsgi_response_add_header(wsgi_req, "Sec-WebSocket-Protocol", 22, proto, proto_len)) return -1;
	}

	if (uwsgi_response_add_header(wsgi_req, "Sec-WebSocket-Accept", 20, accept, 28)) return -1;

	wsgi_req->websocket_last_pong = uwsgi_now();

	return uwsgi_response_write_headers_do(wsgi_req);
}

void uwsgi_websockets_init() {
        uwsgi.websockets_ping = uwsgi_buffer_new(2);
        uwsgi_buffer_append(uwsgi.websockets_ping, "\x89\0", 2);
	uwsgi.websockets_ping_freq = 30;
	uwsgi.websockets_pong_tolerance = 3;
	uwsgi.websockets_max_size = 1024;
}
