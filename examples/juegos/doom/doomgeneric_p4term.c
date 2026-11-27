// SPDX-License-Identifier: GPL-2.0-only
/*
 * doomgeneric for a text terminal (Waveshare ESP32-P4-WIFI6, Linux NOMMU).
 *
 * Doom renders its usual 320x200 frame (8-bit palette, CMAP256).  Each
 * frame is scaled to the terminal and drawn with the upper half block
 * U+2580: the foreground colour is the upper pixel and the background the
 * lower one, so every character cell carries 2 pixels.  Colours are the
 * xterm 256-colour palette (or 24-bit with -truecolor).  Only cells that
 * changed since the last frame are sent, and output is capped at -fps.
 *
 * The board talks to the terminal over SSH on Wi-Fi (~150 KB/s, no SSH
 * compression), so bytes per frame is what limits resolution and speed;
 * the last line shows frames per second and KB per frame.
 *
 * Keys: a terminal reports key presses but not releases.  A key counts as
 * held while the terminal keeps auto-repeating it, and is released when the
 * repeats stop (DG_RELEASE_FIRST_MS after the first press, DG_RELEASE_MS
 * between repeats).
 *
 *   arrows        turn / move          W S         forward / back
 *   A D           strafe               F J Ctrl-F  fire
 *   space E       use / open           1..7        weapons
 *   Tab           map                  Enter Esc   menu
 *   Y N           menu answers         + -         screen size / map zoom
 *
 * Options (besides Doom's own, e.g. -iwad, -warp, -skill):
 *   -cols N       use N columns (default: the terminal width)
 *   -fps N        frames per second sent to the terminal (default 20)
 *   -truecolor    24-bit colour (more bytes per frame)
 *   -hyst N       colour change (squared RGB distance) not worth redrawing
 *                 (default 300; 0 redraws every change)
 *   -nostatus     no status line
 *   -stats        status line with timings (Doom, conversion, network),
 *                 WAD bytes read and free zone memory
 */
#include "doomtype.h"
#include "doomkeys.h"
#include "m_argv.h"
#include "i_video.h"
#include "doomgeneric.h"
#include "w_wad.h"
#include "z_zone.h"
#include "r_defs.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#ifndef CMAP256
#error "build with -DCMAP256: DG_ScreenBuffer holds palette indices"
#endif

extern struct color colors[256];	/* i_video.c, current palette */
extern boolean palette_changed;

#define SRC_W DOOMGENERIC_RESX
#define SRC_H DOOMGENERIC_RESY

#define DG_RELEASE_FIRST_MS 260
#define DG_RELEASE_MS       90

/* ------------------------------------------------------------- output ---- */

static int cols = 80, rows = 30;		/* character cells of the picture */
static int px_w, px_h;				/* picture pixels: cols x 2*rows */
static int fps_cap = 20, truecolor, show_status = 1, show_stats, term_cols = 80;
static uint32_t frame_ms;

static uint8_t *cell_fg, *cell_bg;		/* last frame sent (256-colour) */
static uint32_t *cell_fg24, *cell_bg24;		/* last frame sent (24-bit) */
static int full_redraw = 1;

static int out_fd = 1;	/* the terminal; fd 1 itself goes to a log file */
static char *out;
static size_t out_len, out_cap;

static uint16_t *map_x;				/* picture x -> first source x */
static uint16_t *map_y;				/* picture y -> first source y */
static uint8_t span_x, span_y;			/* source pixels averaged per axis */

static uint8_t pal256[256];			/* palette index -> xterm colour */
static uint8_t rgb_pal[256][3];

static void emit(const char *s, size_t n)
{
	if (out_len + n > out_cap)
		return;		/* sized for the worst case: never happens */
	memcpy(out + out_len, s, n);
	out_len += n;
}

static void emit_str(const char *s)
{
	emit(s, strlen(s));
}

static void emit_num(unsigned v)
{
	char b[12];
	int n = 0;

	do { b[n++] = '0' + v % 10; v /= 10; } while (v);
	while (n) out[out_len++] = b[--n];
}

static void flush_out(void)
{
	size_t off = 0;

	while (off < out_len) {
		ssize_t w = write(out_fd, out + off, out_len - off);
		if (w < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			break;
		}
		off += w;
	}
	out_len = 0;
}

/* xterm 256 colours: 16..231 is a 6x6x6 cube, 232..255 a grey ramp. */
static const uint8_t cube_lv[6] = { 0, 95, 135, 175, 215, 255 };

static int cube_idx(int v)
{
	if (v < 48) return 0;
	if (v < 115) return 1;
	return (v - 35) / 40;
}

static uint8_t rgb_to_256(int r, int g, int b)
{
	int ri = cube_idx(r), gi = cube_idx(g), bi = cube_idx(b);
	int cr = cube_lv[ri], cg = cube_lv[gi], cb = cube_lv[bi];
	int dc = (cr - r) * (cr - r) + (cg - g) * (cg - g) + (cb - b) * (cb - b);
	int avg = (r + g + b) / 3;
	int gi2 = avg > 238 ? 23 : (avg < 3 ? 0 : (avg - 3) / 10);
	int gv = 8 + gi2 * 10;
	int dg = (gv - r) * (gv - r) + (gv - g) * (gv - g) + (gv - b) * (gv - b);

	if (dg < dc)
		return 232 + gi2;
	return 16 + 36 * ri + 6 * gi + bi;
}

/* RGB of the xterm colours 16..255, for the "close enough" test. */
static uint8_t xrgb[256][3];
static int hyst = 300;		/* squared RGB distance kept as "unchanged" (-hyst N) */

static void init_xterm_rgb(void)
{
	for (int i = 16; i < 232; i++) {
		int v = i - 16;
		xrgb[i][0] = cube_lv[v / 36];
		xrgb[i][1] = cube_lv[(v / 6) % 6];
		xrgb[i][2] = cube_lv[v % 6];
	}
	for (int i = 232; i < 256; i++)
		xrgb[i][0] = xrgb[i][1] = xrgb[i][2] = 8 + (i - 232) * 10;
}

static inline int near256(int a, int b)
{
	int dr = xrgb[a][0] - xrgb[b][0], dg = xrgb[a][1] - xrgb[b][1], db = xrgb[a][2] - xrgb[b][2];
	return dr * dr + dg * dg + db * db <= hyst;
}

static void update_palette(void)
{
	for (int i = 0; i < 256; i++) {
		rgb_pal[i][0] = colors[i].r;
		rgb_pal[i][1] = colors[i].g;
		rgb_pal[i][2] = colors[i].b;
		pal256[i] = rgb_to_256(colors[i].r, colors[i].g, colors[i].b);
	}
	palette_changed = false;
	full_redraw = 1;	/* damage/pickup flashes recolour everything */
}

/* Average the source pixels behind picture pixel (x, y). */
static inline void sample(const uint8_t *src, int x, int y, int *r, int *g, int *b)
{
	int sx = map_x[x], sy = map_y[y], n = 0, tr = 0, tg = 0, tb = 0;

	for (int j = 0; j < span_y; j++) {
		const uint8_t *row = src + (sy + j) * SRC_W + sx;
		for (int i = 0; i < span_x; i++) {
			const uint8_t *c = rgb_pal[row[i]];
			tr += c[0]; tg += c[1]; tb += c[2];
			n++;
		}
	}
	*r = tr / n; *g = tg / n; *b = tb / n;
}

static void setup_geometry(void)
{
	struct winsize ws;
	int tcols = 80, trows = 24, p;

	if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
		tcols = ws.ws_col;
		trows = ws.ws_row;
	}
	p = M_CheckParmWithArgs("-cols", 1);
	if (p > 0)
		tcols = atoi(myargv[p + 1]);
	term_cols = tcols;
	if (tcols < 40) tcols = 40;
	if (tcols > SRC_W) tcols = SRC_W;
	if (show_status) trows -= 1;
	if (trows < 10) trows = 10;

	/* Doom's 320x200 is shown at 4:3; a half-block pixel is about square,
	 * so the picture is cols x (cols * 3/4) pixels = cols * 3/8 rows. */
	cols = tcols;
	rows = cols * 3 / 8;
	if (rows > trows) {
		rows = trows;
		cols = rows * 8 / 3;
	}
	if (cols > SRC_W) cols = SRC_W;
	px_w = cols;
	px_h = rows * 2;
	if (px_h > SRC_H) { px_h = SRC_H; rows = px_h / 2; }

	map_x = malloc(px_w * sizeof *map_x);
	map_y = malloc(px_h * sizeof *map_y);
	for (int x = 0; x < px_w; x++) map_x[x] = x * SRC_W / px_w;
	for (int y = 0; y < px_h; y++) map_y[y] = y * SRC_H / px_h;
	span_x = SRC_W / px_w; if (span_x < 1) span_x = 1; if (span_x > 4) span_x = 4;
	span_y = SRC_H / px_h; if (span_y < 1) span_y = 1; if (span_y > 4) span_y = 4;
	/* Never read past the last source row/column. */
	for (int x = 0; x < px_w; x++)
		if (map_x[x] + span_x > SRC_W) map_x[x] = SRC_W - span_x;
	for (int y = 0; y < px_h; y++)
		if (map_y[y] + span_y > SRC_H) map_y[y] = SRC_H - span_y;

	cell_fg = malloc(cols * rows);
	cell_bg = malloc(cols * rows);
	cell_fg24 = malloc(cols * rows * sizeof(uint32_t));
	cell_bg24 = malloc(cols * rows * sizeof(uint32_t));
	/* Worst case per cell: cursor move + two 24-bit colours + glyph. */
	out_cap = (size_t)cols * rows * 48 + 512;
	out = malloc(out_cap);
	if (!map_x || !map_y || !cell_fg || !cell_bg || !cell_fg24 || !cell_bg24 || !out) {
		fprintf(stderr, "doom: out of memory for a %dx%d picture\n", cols, rows);
		exit(1);
	}
}

static void emit_color(int fg, uint32_t c)
{
	emit_str(fg ? "\033[38;" : "\033[48;");
	if (truecolor) {
		emit_str("2;");
		emit_num(c >> 16); emit(";", 1);
		emit_num((c >> 8) & 0xff); emit(";", 1);
		emit_num(c & 0xff);
	} else {
		emit_str("5;");
		emit_num(c);
	}
	emit("m", 1);
}

static uint32_t t_last_frame, t_fps0, t_prev_tick;
static unsigned fps_frames, fps_show, bytes_acc, kb_show;
static unsigned ms_conv, ms_write, ms_doom, conv_show, write_show, doom_show;
extern unsigned long p4_wad_read_bytes, p4_wad_reads;	/* w_file_stdc.c */
static unsigned long wad_b0, wad_r0;
static unsigned wad_kb_show, wad_reads_show, zone_free_show;
int Z_FreeMemory(void);

uint32_t DG_GetTicksMs(void);

void DG_DrawFrame(void)
{
	const uint8_t *src = (const uint8_t *)DG_ScreenBuffer;
	uint32_t now = DG_GetTicksMs();
	int cur_r = -1, cur_c = -1;
	int have_fg = 0, have_bg = 0;
	uint32_t cfg = 0, cbg = 0;

	if (!full_redraw && now - t_last_frame < frame_ms)
		return;
	ms_doom += now - t_prev_tick;	/* Doom's own work since the last frame we sent */
	t_last_frame = now;
	if (palette_changed)
		update_palette();

	for (int r = 0; r < rows; r++) {
		for (int c = 0; c < cols; c++) {
			int tr, tg, tb, br, bgc, bb, i = r * cols + c;
			uint32_t fg, bg;

			sample(src, c, 2 * r, &tr, &tg, &tb);
			sample(src, c, 2 * r + 1, &br, &bgc, &bb);
			if (truecolor) {
				fg = (uint32_t)tr << 16 | tg << 8 | tb;
				bg = (uint32_t)br << 16 | bgc << 8 | bb;
				if (!full_redraw && cell_fg24[i] == fg && cell_bg24[i] == bg)
					continue;
				cell_fg24[i] = fg; cell_bg24[i] = bg;
			} else {
				fg = rgb_to_256(tr, tg, tb);
				bg = rgb_to_256(br, bgc, bb);
				if (!full_redraw) {
					/* Small colour changes are not worth the bytes: keep
					 * what the terminal shows (the error never builds up,
					 * the next frame compares with what was sent). */
					if (near256(fg, cell_fg[i])) fg = cell_fg[i];
					if (near256(bg, cell_bg[i])) bg = cell_bg[i];
					if (cell_fg[i] == fg && cell_bg[i] == bg)
						continue;
				}
				cell_fg[i] = fg; cell_bg[i] = bg;
			}
			if (r == cur_r && c > cur_c) {
				/* same row: cursor forward is shorter than a full move */
				emit_str("\033[");
				if (c - cur_c > 1) emit_num(c - cur_c);
				emit("C", 1);
			} else if (r != cur_r || c != cur_c) {
				emit_str("\033[");
				emit_num(r + 1); emit(";", 1);
				emit_num(c + 1); emit("H", 1);
			}
			if (fg == bg) {
				/* Same colour top and bottom: a space with that background. */
				if (!have_bg || cbg != bg) { emit_color(0, bg); cbg = bg; have_bg = 1; }
				emit(" ", 1);
			} else {
				int nfg = !have_fg || cfg != fg, nbg = !have_bg || cbg != bg;
				if (nfg && nbg && !truecolor) {
					/* both colours in one escape: ESC[38;5;F;48;5;Bm */
					emit_str("\033[38;5;"); emit_num(fg);
					emit_str(";48;5;"); emit_num(bg); emit("m", 1);
				} else {
					if (nfg) emit_color(1, fg);
					if (nbg) emit_color(0, bg);
				}
				cfg = fg; have_fg = 1; cbg = bg; have_bg = 1;
				emit("\xe2\x96\x80", 3);	/* U+2580 upper half block */
			}
			cur_r = r;
			cur_c = c + 1;
		}
	}
	full_redraw = 0;
	uint32_t t_conv = DG_GetTicksMs();
	ms_conv += t_conv - now;

	fps_frames++;
	bytes_acc += out_len;
	if (now - t_fps0 >= 1000) {
		fps_show = fps_frames * 1000 / (now - t_fps0);
		kb_show = fps_frames ? bytes_acc / fps_frames / 1024 : 0;
		conv_show = fps_frames ? ms_conv / fps_frames : 0;
		write_show = fps_frames ? ms_write / fps_frames : 0;
		doom_show = fps_frames ? ms_doom / fps_frames : 0;
		ms_conv = ms_write = ms_doom = 0;
		wad_kb_show = (p4_wad_read_bytes - wad_b0) / 1024;
		wad_reads_show = p4_wad_reads - wad_r0;
		zone_free_show = Z_FreeMemory() / 1024;
		wad_b0 = p4_wad_read_bytes;
		wad_r0 = p4_wad_reads;
		fps_frames = 0;
		bytes_acc = 0;
		t_fps0 = now;
	}
	if (show_status) {
		char st[160];
		int n;

		if (show_stats)
			n = snprintf(st, sizeof st,
				     " %ux%u %u fps %u KB/f doom %u conv %u net %u ms wad %u KB zone %u KB",
				     px_w, px_h, fps_show, kb_show, doom_show, conv_show, write_show,
				     wad_kb_show, zone_free_show);
		else
			n = snprintf(st, sizeof st, " %ux%u  %u fps  %u KB/frame  Ctrl-C quits",
				     px_w, px_h, fps_show, kb_show);
		if (n > term_cols - 1)
			n = term_cols - 1;	/* never wrap: that would scroll the picture */
		emit_str("\033[0m\033[");
		emit_num(rows + 1);
		emit_str(";1H\033[K");
		emit(st, n);
	}
	flush_out();
	t_prev_tick = DG_GetTicksMs();
	ms_write += t_prev_tick - t_conv;
}

/* -------------------------------------------------------------- input ---- */

static struct termios saved_tio;
static int tio_saved;

static void restore_terminal(void)
{
	if (tio_saved)
		tcsetattr(0, TCSANOW, &saved_tio);
	/* colours off, cursor on, leave the alternate screen */
	(void)!write(out_fd, "\033[0m\033[?25h\033[?1049l", 19);
}

static void on_signal(int sig)
{
	char m[40];
	int n = snprintf(m, sizeof m, "doom: signal %d\n", sig);

	restore_terminal();
	(void)!write(2, m, n);
	signal(sig, SIG_DFL);
	raise(sig);
}

#define NKEYS 256
static uint32_t key_until[NKEYS];	/* 0 = up, else release time */
static uint8_t key_repeated[NKEYS];

#define QLEN 64
static struct { uint8_t pressed, key; } q[QLEN];
static int q_head, q_n;

static void push(int pressed, int key)
{
	if (q_n == QLEN) return;
	q[(q_head + q_n) % QLEN].pressed = pressed;
	q[(q_head + q_n) % QLEN].key = key;
	q_n++;
}

static void key_hit(int k)
{
	uint32_t now = DG_GetTicksMs();

	if (!key_until[k]) {
		push(1, k);
		key_repeated[k] = 0;
		key_until[k] = now + DG_RELEASE_FIRST_MS;
	} else {
		key_repeated[k] = 1;
		key_until[k] = now + DG_RELEASE_MS;
	}
}

static int translate(int c)
{
	switch (c) {
	case 'w': case 'W': return KEY_UPARROW;
	case 's': case 'S': return KEY_DOWNARROW;
	case 'a': case 'A': return KEY_STRAFE_L;
	case 'd': case 'D': return KEY_STRAFE_R;
	case 'f': case 'F': case 'j': case 'J': case 6: return KEY_FIRE;
	case ' ': case 'e': case 'E': return KEY_USE;
	case '\r': case '\n': return KEY_ENTER;
	case '\t': return KEY_TAB;
	case 127: case 8: return KEY_BACKSPACE;
	case '+': return KEY_EQUALS;
	default:
		if (c >= 'A' && c <= 'Z') return c - 'A' + 'a';
		return c;
	}
}

static void read_keys(void)
{
	unsigned char b[64];
	int n = read(0, b, sizeof b);

	for (int i = 0; i < n; i++) {
		if (b[i] == 3) {		/* Ctrl-C */
			restore_terminal();
			exit(0);
		}
		if (b[i] == 27) {
			if (i + 2 < n && (b[i + 1] == '[' || b[i + 1] == 'O')) {
				int k = 0;
				switch (b[i + 2]) {
				case 'A': k = KEY_UPARROW; break;
				case 'B': k = KEY_DOWNARROW; break;
				case 'C': k = KEY_RIGHTARROW; break;
				case 'D': k = KEY_LEFTARROW; break;
				}
				i += 2;
				/* skip the rest of longer sequences (F keys, etc.) */
				while (!k && i + 1 < n && !(b[i] >= 0x40 && b[i] <= 0x7e))
					i++;
				if (k) key_hit(k);
				continue;
			}
			key_hit(KEY_ESCAPE);
			continue;
		}
		key_hit(translate(b[i]));
	}

	uint32_t now = DG_GetTicksMs();
	for (int k = 0; k < NKEYS; k++)
		if (key_until[k] && (int32_t)(now - key_until[k]) >= 0) {
			key_until[k] = 0;
			push(0, k);
		}
}

int DG_GetKey(int *pressed, unsigned char *key)
{
	if (!q_n)
		read_keys();
	if (!q_n)
		return 0;
	*pressed = q[q_head].pressed;
	*key = q[q_head].key;
	q_head = (q_head + 1) % QLEN;
	q_n--;
	return 1;
}

/* ------------------------------------------------ P4HDRS patch headers ---- */

/*
 * At start-up Doom reads every wall patch (to build the texture column
 * tables) and every sprite (width and offsets).  On the board's microSD
 * (~27 KB/s) that is minutes.  trim_wad.py stores those headers in one
 * P4HDRS lump: "P4H1", count, then per record lumpnum u16, length u16 and
 * the patch header (width, height, offsets, column offsets).  Records stay
 * 4-byte aligned.  Without the lump, the whole patch is read as usual.
 */
static const patch_t **p4_hdr;
static int p4_hdr_state;	/* 0 not tried, 1 loaded, -1 none */

const patch_t *P4_PatchHeader(int lump)
{
	if (p4_hdr_state == 0) {
		int l = W_CheckNumForName("P4HDRS");

		p4_hdr_state = -1;
		if (l >= 0) {
			const uint8_t *d = W_CacheLumpNum(l, PU_STATIC);
			int len = W_LumpLength(l);
			uint32_t n, pos = 8;

			if (len >= 8 && !memcmp(d, "P4H1", 4)) {
				memcpy(&n, d + 4, 4);
				p4_hdr = calloc(numlumps, sizeof *p4_hdr);
				for (uint32_t k = 0; p4_hdr && k < n && pos + 4 <= (uint32_t)len; k++) {
					uint16_t ln, hl;
					memcpy(&ln, d + pos, 2);
					memcpy(&hl, d + pos + 2, 2);
					if (ln < numlumps && pos + 4 + hl <= (uint32_t)len)
						p4_hdr[ln] = (const patch_t *)(d + pos + 4);
					pos += 4 + hl;
				}
				if (p4_hdr) {
					p4_hdr_state = 1;
					printf("P4HDRS: %u patch and sprite headers\n", n);
				}
			}
		}
	}
	if (p4_hdr_state == 1 && lump >= 0 && (unsigned)lump < numlumps && p4_hdr[lump])
		return p4_hdr[lump];
	return W_CacheLumpNum(lump, PU_CACHE);
}

/* --------------------------------------------------------------- misc ---- */

void DG_Init(void)
{
	struct termios t;
	int p;

	if (M_CheckParm("-truecolor")) truecolor = 1;
	if (M_CheckParm("-nostatus")) show_status = 0;
	if (M_CheckParm("-stats")) show_stats = 1;
	p = M_CheckParmWithArgs("-hyst", 1);
	if (p > 0) hyst = atoi(myargv[p + 1]);
	init_xterm_rgb();
	p = M_CheckParmWithArgs("-fps", 1);
	if (p > 0) fps_cap = atoi(myargv[p + 1]);
	if (fps_cap < 1) fps_cap = 1;
	if (fps_cap > 35) fps_cap = 35;
	frame_ms = 1000 / fps_cap;

	setup_geometry();

	if (tcgetattr(0, &saved_tio) == 0) {
		tio_saved = 1;
		t = saved_tio;
		t.c_lflag &= ~(ICANON | ECHO | ISIG);
		t.c_iflag &= ~(IXON | ICRNL);
		t.c_cc[VMIN] = 0;
		t.c_cc[VTIME] = 0;
		tcsetattr(0, TCSANOW, &t);
	}
	atexit(restore_terminal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);
	signal(SIGSEGV, on_signal);
	signal(SIGBUS, on_signal);
	signal(SIGILL, on_signal);
	signal(SIGFPE, on_signal);
	signal(SIGABRT, on_signal);
	/* Doom prints its start-up and game messages on stdout: send them to
	 * a log so they do not land in the picture; draw on a copy of fd 1. */
	out_fd = dup(1);
	if (out_fd < 0)
		out_fd = 1;
	else {
		int lf = open("/tmp/doom.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (lf >= 0) {
			fflush(stdout);
			dup2(lf, 1);
			close(lf);
			setvbuf(stdout, NULL, _IOLBF, 0);
		}
	}
	/* alternate screen, hide cursor, clear */
	(void)!write(out_fd, "\033[?1049h\033[?25l\033[0m\033[2J", 23);
	t_fps0 = DG_GetTicksMs();
}

void DG_SleepMs(uint32_t ms)
{
	usleep(ms * 1000);
}

uint32_t DG_GetTicksMs(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000u + ts.tv_nsec / 1000000u;
}

void DG_SetWindowTitle(const char *title)
{
	(void)title;
}

int main(int argc, char **argv)
{
	doomgeneric_Create(argc, argv);
	for (;;)
		doomgeneric_Tick();
	return 0;
}
