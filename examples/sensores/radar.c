// SPDX-License-Identifier: GPL-2.0-only
/*
 * radar - read an HLK-LD2410C radar over Bluetooth LE from the Waveshare
 * ESP32-P4-WIFI6 (BLE controller on the C6, HCI over SDIO, no BlueZ).
 *
 * The sensor advertises as "HLK-LD2410_xxxx".  radar connects to it as a
 * BLE central, finds its notify and write characteristics, sends the
 * Bluetooth password, turns on engineering mode and shows, several times a
 * second, the target state and distances and the movement and static
 * energy of every distance gate (0.75 m each by default).
 *
 *   radar                  find the first HLK-LD2410 and show it live
 *   radar -a ADDR          connect to this address (14:e3:ba:eb:df:81)
 *   radar -c PASSWORD      Bluetooth password (default HiLink)
 *   radar -1               print one engineering frame as text and quit
 *   radar -v               log the BLE steps
 *
 * Over Bluetooth the sensor speaks the same frames as on its UART:
 *   commands  FD FC FB FA | len | cmd | value | 04 03 02 01
 *   data      F4 F3 F2 F1 | len | type AA target... [gates] 55 00 | F8 F7 F6 F5
 *
 * Only one BLE tool can use the controller at a time (stop ble-ap first),
 * and the sensor takes one Bluetooth connection: close the phone app.
 * Ctrl-C turns engineering mode off and disconnects.  Needs the
 * esp_hosted_mcu fix in source/0004-waveshare-bt-doble-free.patch: without
 * it, closing while the sensor notifies could crash the kernel.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH       31
#endif
#define BTPROTO_HCI        1
#define HCI_CHANNEL_USER   1
#define HCIDEVDOWN         _IOW('H', 202, int)

#define HCI_COMMAND_PKT    0x01
#define HCI_ACL_PKT        0x02
#define HCI_EVENT_PKT      0x04

#define EVT_DISCONN_COMPL  0x05
#define EVT_CMD_COMPL      0x0E
#define EVT_CMD_STATUS     0x0F
#define EVT_NUM_COMPL_PKTS 0x13
#define EVT_LE_META        0x3E

#define CID_ATT            0x0004
#define CID_LE_SIG         0x0005

#define MTU_WANT           247

struct sockaddr_hci {
	uint16_t hci_family;
	uint16_t hci_dev;
	uint16_t hci_channel;
};

static int sk = -1, verbose;
static volatile sig_atomic_t stopping;

static uint32_t ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000u + ts.tv_nsec / 1000000u;
}

#define V(...) do { if (verbose) fprintf(stderr, __VA_ARGS__); } while (0)

/* --------------------------------------------------------------- HCI ---- */

static int hci_send(uint16_t op, const uint8_t *p, uint8_t n)
{
	uint8_t b[260] = { HCI_COMMAND_PKT, op & 0xff, op >> 8, n };

	if (n) memcpy(b + 4, p, n);
	return write(sk, b, 4 + n) < 0 ? -1 : 0;
}

static int hci_read(uint8_t *b, int max, int wait_ms)
{
	struct pollfd p = { .fd = sk, .events = POLLIN };

	if (poll(&p, 1, wait_ms) <= 0) return -1;
	return read(sk, b, max);
}

static int acl_credits = 1, acl_len = 27;
static void event_in(const uint8_t *p, int n);
static void acl_in(const uint8_t *p, int n);

/* Send a command and wait for its Command Complete/Status; other events
 * and ACL data that arrive meanwhile are handled as usual. */
static int hci_cmd(uint16_t op, const uint8_t *p, uint8_t n, uint8_t *ret, int retmax)
{
	uint8_t b[300];
	uint32_t t0 = ms();

	if (hci_send(op, p, n) < 0) return -1;
	while (ms() - t0 < 4000) {
		int r = hci_read(b, sizeof b, 100);
		if (r < 3) continue;
		if (b[0] == HCI_EVENT_PKT && b[1] == EVT_CMD_COMPL && r >= 7 &&
		    (b[4] | b[5] << 8) == op) {
			if (ret && r > 7) memcpy(ret, b + 7, r - 7 < retmax ? r - 7 : retmax);
			return b[6];
		}
		if (b[0] == HCI_EVENT_PKT && b[1] == EVT_CMD_STATUS && r >= 7 &&
		    (b[5] | b[6] << 8) == op)
			return b[3];
		if (b[0] == HCI_EVENT_PKT) event_in(b + 1, r - 1);
		else if (b[0] == HCI_ACL_PKT) acl_in(b + 1, r - 1);
	}
	fprintf(stderr, "radar: no answer to HCI command 0x%04x\n", op);
	return -1;
}

static void c6_bt_on(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	char r[128];
	int s = socket(AF_UNIX, SOCK_STREAM, 0);

	strcpy(a.sun_path, "/run/eh-wifid.sock");
	if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
		fprintf(stderr, "radar: eh-wifid is not running: cannot turn the C6 BT controller on\n");
		if (s >= 0) close(s);
		return;
	}
	(void)!write(s, "bt-on\n", 6);
	shutdown(s, SHUT_WR);
	(void)!read(s, r, sizeof r);
	close(s);
}

static int open_hci(void)
{
	struct sockaddr_hci addr = { AF_BLUETOOTH, 0, HCI_CHANNEL_USER };
	int tries = 0, downed = 0, kfd;

	sk = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
	if (sk < 0) {
		perror("radar: socket");
		return -1;
	}
	c6_bt_on();
	kfd = open("/sys/module/esp_hosted_mcu/parameters/bt_enable", O_WRONLY);
	if (kfd >= 0) {
		(void)!write(kfd, "1", 1);
		close(kfd);
	}
	while (bind(sk, (struct sockaddr *)&addr, sizeof addr) < 0) {
		if (errno == EBUSY && !downed) {
			downed = 1;
			ioctl(sk, HCIDEVDOWN, 0);
			usleep(200000);
			continue;
		}
		if (errno != ENODEV || ++tries > 40) {
			if (errno == EBUSY)
				fprintf(stderr, "radar: Bluetooth busy: another BLE tool is running (ble-ap stop)\n");
			else if (errno == ENODEV)
				fprintf(stderr, "radar: no hci0: the C6 firmware has no Bluetooth\n");
			else
				perror("radar: bind");
			return -1;
		}
		usleep(500000);
	}
	return 0;
}

/* ---------------------------------------------------- connection, ACL ---- */

static uint16_t conn = 0xffff;
static int disconnected;
static uint8_t peer[6], peer_type;

static uint8_t txq[8][MTU_WANT + 9];
static int txq_len[8], txq_head, txq_n;

static void acl_flush(void)
{
	while (txq_n && acl_credits > 0) {
		if (write(sk, txq[txq_head], txq_len[txq_head]) >= 0)
			acl_credits--;
		txq_head = (txq_head + 1) % 8;
		txq_n--;
	}
}

static void l2cap_send(uint16_t cid, const uint8_t *d, int n)
{
	int s;
	uint8_t *p;

	if (conn == 0xffff || txq_n == 8 || n > MTU_WANT) return;
	s = (txq_head + txq_n) % 8;
	p = txq[s];
	p[0] = HCI_ACL_PKT;
	p[1] = conn & 0xff;
	p[2] = (conn >> 8) & 0x0f;
	p[3] = (n + 4) & 0xff;
	p[4] = (n + 4) >> 8;
	p[5] = n & 0xff;
	p[6] = n >> 8;
	p[7] = cid & 0xff;
	p[8] = cid >> 8;
	memcpy(p + 9, d, n);
	txq_len[s] = 9 + n;
	txq_n++;
	acl_flush();
}

/* ------------------------------------------------------- ATT client ---- */

static int mtu = 23;
static uint8_t att_rsp[MTU_WANT + 8];	/* last response to our request */
static int att_rsp_len, att_rsp_ready;

/* notify / write characteristics found by discovery */
static uint16_t h_notify, h_cccd, h_write;
static uint8_t write_props;

/* Bytes the sensor notified: a stream of frames, maybe split. */
static uint8_t rx[1024];
static int rx_n;

static void att_in(const uint8_t *p, int n)
{
	if (n < 1) return;
	switch (p[0]) {
	case 0x1B:	/* Handle Value Notification */
	case 0x1D:	/* Handle Value Indication */
		if (n >= 3 && (p[1] | p[2] << 8) == h_notify) {
			int k = n - 3;
			if (rx_n + k > (int)sizeof rx) rx_n = 0;	/* lost sync: start over */
			memcpy(rx + rx_n, p + 3, k);
			rx_n += k;
		}
		if (p[0] == 0x1D) {
			uint8_t c = 0x1E;
			l2cap_send(CID_ATT, &c, 1);
		}
		return;
	case 0x02: {	/* the sensor asks our MTU */
		uint8_t r[3] = { 0x03, MTU_WANT & 0xff, MTU_WANT >> 8 };
		l2cap_send(CID_ATT, r, 3);
		return;
	}
	default:
		if (p[0] & 1 || p[0] == 0x01) {	/* a response (or error) to us */
			memcpy(att_rsp, p, n < (int)sizeof att_rsp ? n : (int)sizeof att_rsp);
			att_rsp_len = n;
			att_rsp_ready = 1;
		} else if (!(p[0] & 0x40)) {	/* a request we do not serve */
			uint8_t r[5] = { 0x01, p[0], 0, 0, 0x06 };
			l2cap_send(CID_ATT, r, 5);
		}
	}
}

static void le_sig(const uint8_t *p, int n)
{
	/* Connection Parameter Update Request: accept and apply it. */
	if (n >= 12 && p[0] == 0x12) {
		uint8_t r[6] = { 0x13, p[1], 2, 0, 0, 0 };
		uint8_t u[14];
		l2cap_send(CID_LE_SIG, r, 6);
		u[0] = conn & 0xff; u[1] = conn >> 8;
		memcpy(u + 2, p + 4, 8);	/* min, max, latency, timeout */
		memset(u + 10, 0, 4);
		hci_send(0x2013, u, 14);	/* LE Connection Update */
		V("radar: sensor asked new connection parameters: accepted\n");
	} else if (n >= 4 && (p[0] == 0x06 || p[0] == 0x14 || p[0] == 0x17)) {
		uint8_t r[6] = { 0x01, p[1], 2, 0, 0, 0 };
		l2cap_send(CID_LE_SIG, r, 6);
	}
}

static uint8_t l2buf[MTU_WANT + 64];
static int l2_have, l2_need;

static void acl_in(const uint8_t *p, int n)
{
	int pb, len;

	if (n < 4) return;
	pb = (p[1] >> 4) & 3;
	len = p[2] | p[3] << 8;
	p += 4; n -= 4;
	if (len < n) n = len;
	if (pb == 1) {
		if (!l2_need || l2_have + n > (int)sizeof l2buf) { l2_need = 0; return; }
		memcpy(l2buf + l2_have, p, n);
		l2_have += n;
	} else {
		if (n < 4 || n > (int)sizeof l2buf) { l2_need = 0; return; }
		memcpy(l2buf, p, n);
		l2_have = n;
		l2_need = 4 + (p[0] | p[1] << 8);
	}
	if (!l2_need || l2_have < l2_need) return;
	{
		int cid = l2buf[2] | l2buf[3] << 8, pl = l2_need - 4;
		l2_need = 0;
		if (cid == CID_ATT) att_in(l2buf + 4, pl);
		else if (cid == CID_LE_SIG) le_sig(l2buf + 4, pl);
		/* SMP (security request): not needed, the password is enough */
	}
}

static void event_in(const uint8_t *p, int n)
{
	if (n < 2) return;
	if (p[0] == EVT_NUM_COMPL_PKTS && n >= 3) {
		for (int i = 0; i < p[2] && 3 + 4 * i + 3 < n; i++)
			acl_credits += p[3 + 4 * i + 2] | p[3 + 4 * i + 3] << 8;
		acl_flush();
	} else if (p[0] == EVT_DISCONN_COMPL && n >= 6) {
		V("radar: disconnected, reason 0x%02x\n", p[5]);
		conn = 0xffff;
		disconnected = p[5] ? p[5] : 0x16;
	} else if (p[0] == EVT_LE_META && n >= 14 && (p[2] == 0x01 || p[2] == 0x0A)) {
		if (p[3]) {
			disconnected = 0x100 | p[3];
			return;
		}
		conn = (p[4] | p[5] << 8) & 0x0fff;
	}
}

/* Pump HCI until the ATT response arrives (or timeout / disconnect). */
static int att_wait(int wait_ms)
{
	uint8_t b[300];
	uint32_t t0 = ms();

	while (!att_rsp_ready && !disconnected && !stopping && ms() - t0 < (uint32_t)wait_ms) {
		int r = hci_read(b, sizeof b, 50);
		if (r < 2) continue;
		if (b[0] == HCI_EVENT_PKT) event_in(b + 1, r - 1);
		else if (b[0] == HCI_ACL_PKT) acl_in(b + 1, r - 1);
	}
	if (!att_rsp_ready) return -1;
	att_rsp_ready = 0;
	return att_rsp_len;
}

static int att_req(const uint8_t *req, int n)
{
	att_rsp_ready = 0;
	l2cap_send(CID_ATT, req, n);
	return att_wait(5000);
}

struct chr { uint16_t decl, val; uint8_t props; uint16_t uuid16; };
static struct chr chrs[32];
static int nchr;

static int discover(void)
{
	uint16_t start = 1;

	/* All characteristic declarations (Read By Type 0x2803). */
	while (start && nchr < 32) {
		uint8_t q[7] = { 0x08, start & 0xff, start >> 8, 0xff, 0xff, 0x03, 0x28 };
		int n = att_req(q, 7);
		if (n < 2 || att_rsp[0] != 0x09) break;	/* error = no more */
		int each = att_rsp[1];
		uint16_t last = start;
		for (int o = 2; o + each <= n && nchr < 32; o += each) {
			struct chr *c = &chrs[nchr++];
			c->decl = att_rsp[o] | att_rsp[o + 1] << 8;
			c->props = att_rsp[o + 2];
			c->val = att_rsp[o + 3] | att_rsp[o + 4] << 8;
			c->uuid16 = each == 7 ? (att_rsp[o + 5] | att_rsp[o + 6] << 8) : 0;
			if (each == 21)	/* 128-bit: keep bytes 12..13 (the 16-bit alias) */
				c->uuid16 = att_rsp[o + 5 + 12] | att_rsp[o + 5 + 13] << 8;
			last = c->decl;
			V("radar: char decl 0x%04x value 0x%04x props 0x%02x uuid 0x%04x\n",
			  c->decl, c->val, c->props, c->uuid16);
		}
		start = last == 0xffff ? 0 : last + 1;
	}
	if (!nchr) return -1;

	/* Notify: 0xFFF1 if present, else the first notify that is not the
	 * GATT Service Changed (0x2A05).  Write: 0xFFF2, else the first
	 * writable one. */
	for (int i = 0; i < nchr; i++)
		if (chrs[i].uuid16 == 0xFFF1 && (chrs[i].props & 0x30)) h_notify = chrs[i].val;
	for (int i = 0; i < nchr && !h_notify; i++)
		if ((chrs[i].props & 0x30) && chrs[i].uuid16 != 0x2A05) h_notify = chrs[i].val;
	for (int i = 0; i < nchr; i++)
		if (chrs[i].uuid16 == 0xFFF2 && (chrs[i].props & 0x0C)) {
			h_write = chrs[i].val; write_props = chrs[i].props;
		}
	for (int i = 0; i < nchr && !h_write; i++)
		if ((chrs[i].props & 0x0C) && chrs[i].uuid16 >= 0xFF00) {
			h_write = chrs[i].val; write_props = chrs[i].props;
		}
	if (!h_notify || !h_write) return -1;

	/* CCCD: descriptor 0x2902 between the notify value and the next decl. */
	uint16_t end = 0xffff;
	for (int i = 0; i < nchr; i++)
		if (chrs[i].decl > h_notify && chrs[i].decl - 1 < end) end = chrs[i].decl - 1;
	for (uint16_t h = h_notify + 1; h && h <= end; ) {
		uint8_t q[5] = { 0x04, h & 0xff, h >> 8, end & 0xff, end >> 8 };
		int n = att_req(q, 5);
		if (n < 2 || att_rsp[0] != 0x05) break;
		int each = att_rsp[1] == 1 ? 4 : 18, o;
		uint16_t lastd = h;
		for (o = 2; o + each <= n; o += each) {
			uint16_t dh = att_rsp[o] | att_rsp[o + 1] << 8;
			if (each == 4 && (att_rsp[o + 2] | att_rsp[o + 3] << 8) == 0x2902)
				h_cccd = dh;
			lastd = dh;
		}
		if (h_cccd || lastd == 0xffff) break;
		h = lastd + 1;
	}
	if (!h_cccd) h_cccd = h_notify + 1;	/* usual layout */
	V("radar: notify 0x%04x (cccd 0x%04x), write 0x%04x\n", h_notify, h_cccd, h_write);
	return 0;
}

static void att_write(uint16_t h, const uint8_t *d, int n, int with_rsp)
{
	uint8_t q[MTU_WANT];

	q[0] = with_rsp ? 0x12 : 0x52;
	q[1] = h & 0xff;
	q[2] = h >> 8;
	memcpy(q + 3, d, n);
	if (with_rsp)
		att_req(q, 3 + n);
	else
		l2cap_send(CID_ATT, q, 3 + n);
}

/* ----------------------------------------------------- LD2410 frames ---- */

static const uint8_t CMD_HDR[4] = { 0xFD, 0xFC, 0xFB, 0xFA };
static const uint8_t CMD_END[4] = { 0x04, 0x03, 0x02, 0x01 };
static const uint8_t DAT_HDR[4] = { 0xF4, 0xF3, 0xF2, 0xF1 };
static const uint8_t DAT_END[4] = { 0xF8, 0xF7, 0xF6, 0xF5 };

/* What the last frames said. */
static int ack_cmd = -1, ack_status;
static struct {
	int valid, eng, state, mdist, menergy, sdist, senergy, ddist;
	int ngm, ngs, mg[16], sg[16];
	uint32_t at;
} cur;
static unsigned frames;

static void parse_frames(void)
{
	int i = 0;

	while (i + 10 <= rx_n) {
		int is_cmd = !memcmp(rx + i, CMD_HDR, 4), is_dat = !memcmp(rx + i, DAT_HDR, 4);
		if (!is_cmd && !is_dat) { i++; continue; }
		int len = rx[i + 4] | rx[i + 5] << 8;
		if (len > 200) { i++; continue; }
		if (i + 6 + len + 4 > rx_n) break;	/* wait for the rest */
		const uint8_t *d = rx + i + 6;
		if (memcmp(d + len, is_cmd ? CMD_END : DAT_END, 4)) { i++; continue; }
		if (is_cmd && len >= 4) {
			ack_cmd = d[0] | d[1] << 8;
			ack_status = d[2] | d[3] << 8;
			V("radar: ack 0x%04x status %d\n", ack_cmd, ack_status);
		} else if (is_dat && len >= 11 && d[1] == 0xAA) {
			cur.eng = d[0] == 0x01;
			cur.state = d[2];
			cur.mdist = d[3] | d[4] << 8;
			cur.menergy = d[5];
			cur.sdist = d[6] | d[7] << 8;
			cur.senergy = d[8];
			cur.ddist = d[9] | d[10] << 8;
			cur.ngm = cur.ngs = 0;
			if (cur.eng && len >= 13) {
				int ngm = d[11] + 1, ngs = d[12] + 1;
				if (ngm <= 16 && ngs <= 16 && 13 + ngm + ngs <= len) {
					memcpy(cur.mg, (int[16]){0}, sizeof cur.mg);
					for (int k = 0; k < ngm; k++) cur.mg[k] = d[13 + k];
					for (int k = 0; k < ngs; k++) cur.sg[k] = d[13 + ngm + k];
					cur.ngm = ngm;
					cur.ngs = ngs;
				}
			}
			cur.valid = 1;
			cur.at = ms();
			frames++;
		}
		i += 6 + len + 4;
	}
	if (i) {
		memmove(rx, rx + i, rx_n - i);
		rx_n -= i;
	}
}

/* Send a command frame and wait for its ACK (cmd | 0x0100). */
static int ld_cmd(uint16_t cmd, const uint8_t *val, int vlen, int wait_ms)
{
	uint8_t f[64];
	int n = 0, len = 2 + vlen;
	uint32_t t0;
	uint8_t b[300];

	memcpy(f, CMD_HDR, 4); n = 4;
	f[n++] = len & 0xff; f[n++] = len >> 8;
	f[n++] = cmd & 0xff; f[n++] = cmd >> 8;
	memcpy(f + n, val, vlen); n += vlen;
	memcpy(f + n, CMD_END, 4); n += 4;

	ack_cmd = -1;
	att_write(h_write, f, n, (write_props & 0x08) != 0);
	t0 = ms();
	while (ms() - t0 < (uint32_t)wait_ms && !disconnected && !stopping) {
		int r = hci_read(b, sizeof b, 50);
		if (r >= 2) {
			if (b[0] == HCI_EVENT_PKT) event_in(b + 1, r - 1);
			else if (b[0] == HCI_ACL_PKT) acl_in(b + 1, r - 1);
		}
		parse_frames();
		if (ack_cmd == (cmd | 0x0100))
			return ack_status;
	}
	return -1;
}

/* --------------------------------------------------------- display ---- */

static const char *state_name(int s)
{
	switch (s) {
	case 0: return "no hay nadie";
	case 1: return "alguien en movimiento";
	case 2: return "alguien quieto";
	case 3: return "alguien (movimiento y quieto)";
	default: return "?";
	}
}

static void bar(char *o, int v, int width)
{
	/* v 0..100 as eighth-blocks */
	static const char *part[8] = { "", "▏", "▎", "▍", "▌", "▋", "▊", "▉" };
	int units = v * width * 8 / 100, full = units / 8, rest = units % 8, k = 0;

	o[0] = 0;
	for (int i = 0; i < full; i++) strcat(o, "█");
	strcat(o, part[rest]);
	k = full + (rest ? 1 : 0);
	for (; k < width; k++) strcat(o, " ");
}

static void show(const char *name)
{
	char b1[128], b2[128];

	printf("\033[H\033[J");
	printf("Radar %s  %02x:%02x:%02x:%02x:%02x:%02x   (Ctrl-C sale)\n\n", name,
	       peer[5], peer[4], peer[3], peer[2], peer[1], peer[0]);
	if (!cur.valid) {
		printf("esperando datos del sensor...\n");
		fflush(stdout);
		return;
	}
	printf("estado: %s\n", state_name(cur.state));
	printf("en movimiento: %4d cm, energia %3d     quieto: %4d cm, energia %3d\n\n",
	       cur.mdist, cur.menergy, cur.sdist, cur.senergy);
	if (cur.ngm || cur.ngs) {
		int ng = cur.ngm > cur.ngs ? cur.ngm : cur.ngs;
		printf("zona  distancia      movimiento                quieto\n");
		for (int g = 0; g < ng; g++) {
			int m = g < cur.ngm ? cur.mg[g] : 0, s = g < cur.ngs ? cur.sg[g] : 0;
			bar(b1, m > 100 ? 100 : m, 20);
			bar(b2, s > 100 ? 100 : s, 20);
			printf(" %d   %4.2f-%4.2f m  %s %3d  %s %3d\n", g, g * 0.75, (g + 1) * 0.75,
			       b1, m, b2, s);
		}
		printf("\nzonas de 0,75 m (resolucion de fabrica); energia 0-100\n");
	} else {
		printf("(sin datos por zona: el modo ingenieria no se activo)\n");
	}
	printf("cuadros recibidos: %u\n", frames);
	fflush(stdout);
}

/* ------------------------------------------------------------ main ---- */

static void on_sig(int s)
{
	(void)s;
	stopping = 1;
}

static int parse_addr(const char *s, uint8_t a[6])
{
	unsigned v[6];

	if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
		return -1;
	for (int i = 0; i < 6; i++) a[5 - i] = v[i];
	return 0;
}

/* Scan up to 15 s for an advertiser whose name starts with prefix. */
static int find_sensor(const char *prefix, char *name, int nmax)
{
	uint8_t sp[7] = { 0x01, 0x60, 0x00, 0x30, 0x00, 0x00, 0x00 };
	uint8_t en[2] = { 1, 0 }, dis[2] = { 0, 0 }, b[300];
	uint32_t t0 = ms();
	int found = 0;

	if (hci_cmd(0x200B, sp, 7, 0, 0) || hci_cmd(0x200C, en, 2, 0, 0)) return -1;
	while (!found && !stopping && ms() - t0 < 15000) {
		int r = hci_read(b, sizeof b, 200);
		if (r < 6 || b[0] != HCI_EVENT_PKT || b[1] != EVT_LE_META || b[3] != 0x02) continue;
		const uint8_t *q = b + 5;
		int rem = r - 5;
		for (int i = 0; i < b[4] && rem >= 10 && !found; i++) {
			int len = q[8];
			if (rem < 10 + len) break;
			for (int k = 0; k + 1 < len; ) {
				int l = q[9 + k], t = q[10 + k];
				if (!l || k + 1 + l > len) break;
				if ((t == 0x08 || t == 0x09) && l - 1 >= (int)strlen(prefix) &&
				    !memcmp(q + 11 + k, prefix, strlen(prefix))) {
					int nl = l - 1 < nmax - 1 ? l - 1 : nmax - 1;
					memcpy(name, q + 11 + k, nl);
					name[nl] = 0;
					peer_type = q[1];
					memcpy(peer, q + 2, 6);
					found = 1;
					break;
				}
				k += 1 + l;
			}
			q += 10 + len;
			rem -= 10 + len;
		}
	}
	hci_cmd(0x200C, dis, 2, 0, 0);
	return found ? 0 : -1;
}

int main(int argc, char **argv)
{
	const char *password = "HiLink", *prefix = "HLK-LD2410";
	char name[32] = "HLK-LD2410";
	int have_addr = 0, once = 0;
	uint8_t ret[8];

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-a") && i + 1 < argc) {
			if (parse_addr(argv[++i], peer)) { fprintf(stderr, "radar: bad address\n"); return 2; }
			have_addr = 1;
		} else if (!strcmp(argv[i], "-c") && i + 1 < argc) {
			password = argv[++i];
		} else if (!strcmp(argv[i], "-1")) {
			once = 1;
		} else if (!strcmp(argv[i], "-v")) {
			verbose = 1;
		} else {
			fprintf(stderr, "uso: radar [-a AA:BB:CC:DD:EE:FF] [-c CLAVE] [-1] [-v]\n");
			return 2;
		}
	}
	if (strlen(password) != 6) {
		fprintf(stderr, "radar: the LD2410 Bluetooth password has 6 characters\n");
		return 2;
	}
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	if (open_hci() < 0) return 2;
	if (hci_cmd(0x0C03, 0, 0, 0, 0)) return 3;	/* Reset */
	{
		uint8_t m[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0x1f, 0x00, 0x20 };
		hci_cmd(0x0C01, m, 8, 0, 0);		/* events + LE Meta */
	}
	if (hci_cmd(0x2002, 0, 0, ret, 3) == 0 && (ret[0] | ret[1] << 8)) {
		acl_len = ret[0] | ret[1] << 8;
		acl_credits = ret[2] ? ret[2] : 1;
	}

	if (!have_addr) {
		fprintf(stderr, "radar: looking for %s...\n", prefix);
		if (find_sensor(prefix, name, sizeof name)) {
			fprintf(stderr, "radar: no %s found in 15 s (is the sensor on, with "
				"Bluetooth on and the phone app closed?)\n", prefix);
			return 4;
		}
	}
	fprintf(stderr, "radar: connecting to %s %02x:%02x:%02x:%02x:%02x:%02x...\n", name,
		peer[5], peer[4], peer[3], peer[2], peer[1], peer[0]);

	{
		uint8_t c[25] = { 0x60, 0x00, 0x30, 0x00, 0x00, peer_type };
		memcpy(c + 6, peer, 6);
		c[12] = 0x00;			/* own address public */
		c[13] = 0x18; c[14] = 0;	/* interval 30 ms .. */
		c[15] = 0x28; c[16] = 0;	/* .. 50 ms */
		c[17] = 0; c[18] = 0;		/* latency */
		c[19] = 0xF4; c[20] = 0x01;	/* supervision 5 s */
		c[21] = c[22] = c[23] = c[24] = 0;
		if (hci_cmd(0x200D, c, 25, 0, 0)) {
			fprintf(stderr, "radar: LE Create Connection refused\n");
			return 5;
		}
	}
	{
		uint8_t b[300];
		uint32_t t0 = ms();
		while (conn == 0xffff && !disconnected && !stopping && ms() - t0 < 10000) {
			int r = hci_read(b, sizeof b, 100);
			if (r >= 2 && b[0] == HCI_EVENT_PKT) event_in(b + 1, r - 1);
		}
		if (conn == 0xffff) {
			hci_cmd(0x200E, 0, 0, 0, 0);	/* Create Connection Cancel */
			fprintf(stderr, "radar: could not connect (is the phone app connected to it?)\n");
			return 5;
		}
	}
	V("radar: connected, handle 0x%03x\n", conn);

	{
		uint8_t q[3] = { 0x02, MTU_WANT & 0xff, MTU_WANT >> 8 };
		if (att_req(q, 3) >= 3 && att_rsp[0] == 0x03) {
			int sm = att_rsp[1] | att_rsp[2] << 8;
			mtu = sm < MTU_WANT ? sm : MTU_WANT;
			if (mtu > acl_len - 4) mtu = acl_len - 4;
			if (mtu < 23) mtu = 23;
		}
		V("radar: ATT MTU %d\n", mtu);
	}
	if (discover()) {
		fprintf(stderr, "radar: the sensor's data characteristics were not found (radar -v shows them)\n");
		goto out;
	}
	{
		uint8_t on[2] = { 0x01, 0x00 };
		att_write(h_cccd, on, 2, 1);
	}

	/* Bluetooth password (0x00A8), then config mode, engineering mode on,
	 * config mode off. */
	{
		int st = ld_cmd(0x00A8, (const uint8_t *)password, 6, 3000);
		if (st > 0) {
			fprintf(stderr, "radar: the sensor refused the password (radar -c CLAVE)\n");
			goto out;
		}
		if (st < 0)
			V("radar: no answer to the password: trying without it\n");
	}
	{
		uint8_t v1[2] = { 0x01, 0x00 };
		if (ld_cmd(0x00FF, v1, 2, 3000) < 0)
			fprintf(stderr, "radar: no answer to 'enable configuration'\n");
		if (ld_cmd(0x0062, 0, 0, 3000) < 0)
			fprintf(stderr, "radar: no answer to 'engineering mode on'\n");
		ld_cmd(0x00FE, 0, 0, 3000);
	}

	{
		uint8_t b[300];
		uint32_t last_show = 0, t_start = ms();
		while (!stopping && !disconnected) {
			int r = hci_read(b, sizeof b, 50);
			if (r >= 2) {
				if (b[0] == HCI_EVENT_PKT) event_in(b + 1, r - 1);
				else if (b[0] == HCI_ACL_PKT) acl_in(b + 1, r - 1);
			}
			parse_frames();
			if (once && cur.valid && (cur.ngm || ms() - t_start > 5000)) {
				printf("estado=%d (%s) mov=%dcm/%d quieto=%dcm/%d deteccion=%dcm",
				       cur.state, state_name(cur.state), cur.mdist, cur.menergy,
				       cur.sdist, cur.senergy, cur.ddist);
				if (cur.ngm) {
					printf(" zonas_mov=");
					for (int g = 0; g < cur.ngm; g++) printf("%s%d", g ? "," : "", cur.mg[g]);
					printf(" zonas_quieto=");
					for (int g = 0; g < cur.ngs; g++) printf("%s%d", g ? "," : "", cur.sg[g]);
				}
				printf("\n");
				break;
			}
			if (once && ms() - t_start > 15000) {
				fprintf(stderr, "radar: no data frames from the sensor in 15 s\n");
				break;
			}
			if (!once && ms() - last_show >= 200) {
				show(name);
				last_show = ms();
			}
		}
	}

out:
	if (conn != 0xffff) {
		uint8_t v1[2] = { 0x01, 0x00 };
		/* leave the sensor as it was: engineering mode off */
		if (ld_cmd(0x00FF, v1, 2, 1500) >= 0) {
			ld_cmd(0x0063, 0, 0, 1500);
			ld_cmd(0x00FE, 0, 0, 1500);
		}
		uint8_t d[3] = { conn & 0xff, conn >> 8, 0x13 };
		hci_cmd(0x0406, d, 3, 0, 0);
		/* Wait for Disconnection Complete before closing hci0: frames
		 * that arrive after the close hit a double free in older
		 * esp_hosted_mcu modules (fixed by its patch 0003). */
		uint8_t b[300];
		uint32_t t0 = ms();
		while (conn != 0xffff && ms() - t0 < 3000) {
			int r = hci_read(b, sizeof b, 50);
			if (r >= 2 && b[0] == HCI_EVENT_PKT) event_in(b + 1, r - 1);
		}
	}
	/* Quiet the controller (no scan, no connection, no events), then
	 * drain whatever is still in flight. */
	hci_cmd(0x0C03, 0, 0, 0, 0);
	{
		uint8_t b[300];
		uint32_t t0 = ms();
		while (ms() - t0 < 300)
			(void)hci_read(b, sizeof b, 50);
	}
	if (!once) printf("\033[0m\n");
	if (disconnected && !stopping)
		fprintf(stderr, "radar: the sensor disconnected (reason 0x%02x)\n", disconnected & 0xff);
	close(sk);
	return 0;
}
