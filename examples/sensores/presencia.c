// SPDX-License-Identifier: GPL-2.0-only
/*
 * presencia - presence from an HLK-LD2410C radar on the Waveshare
 * ESP32-P4-WIFI6 (Linux NOMMU, libgpiod 2).
 *
 * The LD2410C's OUT pin is high while it detects a person (moving or
 * still) and goes low a few seconds after nobody is left.  This board
 * has no GPIO interrupts in Linux, so the pin is read every 100 ms; the
 * line is requested once, so each read is one ioctl, not a new process.
 *
 *   presencia             show the state and every change, with the time
 *                         and how long the previous state lasted
 *   presencia ahora       print the state once; exit 0 = someone, 1 = nobody
 *   presencia -p GPIO     another pin (default 22)
 *
 * Needs root: /dev/gpiochip* belong to root on this image.
 * Wiring used: OUT -> GPIO22, VCC -> 3V3 (5 V per the datasheet), GND.
 */
#include <dirent.h>
#include <errno.h>
#include <gpiod.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define POLL_MS     100
#define STABLE_READS 3		/* 300 ms the same before a change counts */

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

/* "/dev/gpiochipN" of bank 0 or 1, from /sys/bus/platform/devices/... */
static int bank_chip_path(int bank, char *path, size_t len)
{
	char dir[96];
	struct dirent *e;
	DIR *d;

	snprintf(dir, sizeof(dir),
		 "/sys/bus/platform/devices/500e0000.gpio-bank%d", bank);
	d = opendir(dir);
	if (!d)
		return -1;
	while ((e = readdir(d))) {
		if (!strncmp(e->d_name, "gpiochip", 8)) {
			snprintf(path, len, "/dev/%s", e->d_name);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

/* Request a header GPIO as input with no bias: the sensor drives it. */
static struct gpiod_line_request *request_input(int gpio, unsigned int *line)
{
	struct gpiod_line_request *req = NULL;
	struct gpiod_request_config *rcfg = NULL;
	struct gpiod_line_settings *ls = NULL;
	struct gpiod_line_config *lcfg = NULL;
	struct gpiod_chip *chip;
	char path[PATH_MAX];
	int bank = gpio >= 32;

	if (gpio < 0 || gpio > 56) {
		fprintf(stderr, "presencia: GPIO %d fuera de rango (0..56)\n", gpio);
		return NULL;
	}
	if (bank_chip_path(bank, path, sizeof(path))) {
		fprintf(stderr, "presencia: el banco GPIO %d no esta registrado\n", bank);
		return NULL;
	}
	*line = gpio - 32 * bank;
	chip = gpiod_chip_open(path);
	if (!chip) {
		if (errno == EACCES)
			fprintf(stderr, "presencia: %s es solo de root; entra como root "
				"(ssh root@...)\n", path);
		else
			fprintf(stderr, "presencia: %s: %s\n", path, strerror(errno));
		return NULL;
	}
	ls = gpiod_line_settings_new();
	lcfg = gpiod_line_config_new();
	rcfg = gpiod_request_config_new();
	if (!ls || !lcfg || !rcfg) {
		fprintf(stderr, "presencia: sin memoria\n");
		goto out;
	}
	gpiod_line_settings_set_direction(ls, GPIOD_LINE_DIRECTION_INPUT);
	gpiod_line_settings_set_bias(ls, GPIOD_LINE_BIAS_DISABLED);
	if (gpiod_line_config_add_line_settings(lcfg, line, 1, ls)) {
		fprintf(stderr, "presencia: %s\n", strerror(errno));
		goto out;
	}
	gpiod_request_config_set_consumer(rcfg, "presencia");
	req = gpiod_chip_request_lines(chip, rcfg, lcfg);
	if (!req)
		fprintf(stderr, "presencia: GPIO%d: %s (lo usa otro driver?  el DTB "
			"tiene que tener el SPI del conector desactivado)\n",
			gpio, strerror(errno));
out:
	if (rcfg)
		gpiod_request_config_free(rcfg);
	if (lcfg)
		gpiod_line_config_free(lcfg);
	if (ls)
		gpiod_line_settings_free(ls);
	gpiod_chip_close(chip);
	return req;
}

static int read_pin(struct gpiod_line_request *req, unsigned int line)
{
	enum gpiod_line_value v = gpiod_line_request_get_value(req, line);

	return v == GPIOD_LINE_VALUE_ACTIVE ? 1 : v == GPIOD_LINE_VALUE_INACTIVE ? 0 : -1;
}

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void clock_str(char *b, size_t n)
{
	time_t t = time(NULL);
	struct tm tm;

	localtime_r(&t, &tm);
	strftime(b, n, "%H:%M:%S", &tm);
}

static void lasted(char *b, size_t n, double s)
{
	long x = (long)(s + 0.5);

	if (x < 60)
		snprintf(b, n, "%ld s", x);
	else if (x < 3600)
		snprintf(b, n, "%ld min %ld s", x / 60, x % 60);
	else
		snprintf(b, n, "%ld h %ld min", x / 3600, (x % 3600) / 60);
}

static void usage(void)
{
	fprintf(stderr,
		"uso: presencia [-p GPIO]          cambios en vivo (Ctrl-C sale)\n"
		"     presencia [-p GPIO] ahora    el estado una vez: sale 0 si hay alguien, 1 si no\n"
		"     sensor HLK-LD2410C, OUT en GPIO22 salvo -p\n");
}

int main(int argc, char **argv)
{
	struct gpiod_line_request *req;
	unsigned int line;
	int gpio = 22, once = 0;
	char t[16], d[32];

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-p") && i + 1 < argc)
			gpio = atoi(argv[++i]);
		else if (!strcmp(argv[i], "ahora") || !strcmp(argv[i], "-1"))
			once = 1;
		else {
			usage();
			return 2;
		}
	}

	req = request_input(gpio, &line);
	if (!req)
		return 2;

	if (once) {
		int v = read_pin(req, line);
		gpiod_line_request_release(req);
		if (v < 0) {
			fprintf(stderr, "presencia: no se pudo leer GPIO%d\n", gpio);
			return 2;
		}
		puts(v ? "hay alguien" : "no hay nadie");
		return v ? 0 : 1;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	setvbuf(stdout, NULL, _IOLBF, 0);

	int state = read_pin(req, line), cand = state, same = 0;
	double since = now_s();

	if (state < 0) {
		fprintf(stderr, "presencia: no se pudo leer GPIO%d\n", gpio);
		return 2;
	}
	clock_str(t, sizeof t);
	printf("%s  %s   (sensor en GPIO%d; Ctrl-C sale)\n", t,
	       state ? "hay alguien" : "no hay nadie", gpio);

	while (!stop) {
		usleep(POLL_MS * 1000);
		int v = read_pin(req, line);
		if (v < 0 || v == state) {
			same = 0;
			continue;
		}
		if (v != cand) {
			cand = v;
			same = 1;
		} else if (++same >= STABLE_READS) {
			double tnow = now_s();
			clock_str(t, sizeof t);
			lasted(d, sizeof d, tnow - since);
			if (v)
				printf("%s  llego alguien         (no hubo nadie %s)\n", t, d);
			else
				printf("%s  no hay nadie          (hubo alguien %s)\n", t, d);
			state = v;
			since = tnow;
			same = 0;
		}
	}
	gpiod_line_request_release(req);
	return 0;
}
