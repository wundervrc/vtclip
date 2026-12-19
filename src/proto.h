/* SPDX-License-Identifier: MIT */
/* vtclip wire protocol shared by vtclipd (root), vtclip-x and vtclip (CLI).
 *
 * Transport: AF_UNIX SOCK_STREAM at VTCLIP_SOCKET_PATH.
 * Every message in both directions is a frame:
 *
 *     u8  type
 *     u32 length   (little endian, payload bytes, <= VTCLIP_MAX_PAYLOAD)
 *     u8  payload[length]
 *
 * Requests (client -> daemon):
 *   VTCLIP_REQ_GET    payload empty. Reply VTCLIP_REP_OK with the current
 *                     console selection as UTF-8 ('\n' line endings).
 *   VTCLIP_REQ_SET    payload = UTF-8 text. Daemon sanitizes it and loads it
 *                     into the console selection (now if a text VT is in the
 *                     foreground, otherwise on the next switch to a text VT).
 *                     Reply VTCLIP_REP_OK, empty payload.
 *   VTCLIP_REQ_GET_RAW like GET but always returns the normalized kernel
 *                     buffer (what a gpm paste would insert), bypassing the
 *                     cached original text. For debugging.
 *   VTCLIP_REQ_WATCH  payload empty. Reply VTCLIP_REP_OK, then the daemon
 *                     pushes VTCLIP_EVT_VT frames on this connection whenever
 *                     the foreground VT changes (and once immediately).
 *                     After WATCH the client may still send GET/SET on the
 *                     same connection; replies and events are interleaved,
 *                     so clients must dispatch on frame type.
 *
 * Replies / events (daemon -> client):
 *   VTCLIP_REP_OK     payload depends on request.
 *   VTCLIP_REP_ERR    payload = short human readable ASCII reason.
 *   VTCLIP_EVT_VT     payload = struct vtclip_evt_vt (packed, 8 bytes).
 *   VTCLIP_EVT_SEL    payload empty. Sent to watchers when another client
 *                     set the selection, so they can GET it.
 */
#ifndef VTCLIP_PROTO_H
#define VTCLIP_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define VTCLIP_SOCKET_PATH "/run/vtclip/vtclip.sock"
#define VTCLIP_MAX_PAYLOAD (1u << 20) /* 1 MiB hard cap per frame */
#define VTCLIP_HDR_LEN 5

enum vtclip_type {
	VTCLIP_REQ_GET = 'G',
	VTCLIP_REQ_GET_RAW = 'R',
	VTCLIP_REQ_SET = 'S',
	VTCLIP_REQ_WATCH = 'W',
	VTCLIP_REP_OK = 'o',
	VTCLIP_REP_ERR = 'e',
	VTCLIP_EVT_VT = 'v',
	VTCLIP_EVT_SEL = 's',
};

enum vtclip_vt_mode {
	VTCLIP_MODE_TEXT = 0,
	VTCLIP_MODE_GRAPHICS = 1,
};

struct vtclip_evt_vt {
	uint32_t vt;   /* foreground VT number, 1-based (little endian) */
	uint32_t mode; /* enum vtclip_vt_mode (little endian) */
} __attribute__((packed));

/* Blocking helpers (proto.c). All return 0 on success, -1 on error/EOF
 * (errno set; EPROTO for malformed frames, EMSGSIZE for oversize). */
int vtclip_write_frame(int fd, uint8_t type, const void *buf, size_t len);
/* Reads one frame. *buf is malloc'd (NUL-terminated for convenience, the
 * terminator is not counted in *len). Caller frees. */
int vtclip_read_frame(int fd, uint8_t *type, char **buf, size_t *len);

/* Connects to the daemon socket. Returns fd or -1. */
int vtclip_connect(void);

#endif
