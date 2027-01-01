// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * g3000t-zwave-probe — Lightweight Silicon Labs ZGM130S Z-Wave 700 SerialAPI
 * probe utility for Sony NSD-G3000T (/dev/ttyHS0 @ 115200 8N1).
 *
 * Queries standard Z-Wave SerialAPI read-only commands (NO RF transmission):
 *   - FUNC_ID_ZW_GET_VERSION (0x15)
 *   - FUNC_ID_MEMORY_GET_ID  (0x20)
 *   - FUNC_ID_SERIAL_API_GET_CAPABILITIES (0x07)
 *   - FUNC_ID_SERIAL_API_GET_INIT_DATA    (0x02)
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define SOF 0x01
#define ACK 0x06
#define NAK 0x15
#define CAN 0x18

static int open_serial(const char *dev)
{
	int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0) {
		fprintf(stderr, "open(%s): %s\n", dev, strerror(errno));
		return -1;
	}
	struct termios tio;
	if (tcgetattr(fd, &tio) < 0) {
		perror("tcgetattr");
		close(fd);
		return -1;
	}
	cfmakeraw(&tio);
	cfsetispeed(&tio, B115200);
	cfsetospeed(&tio, B115200);
	tio.c_cflag = (tio.c_cflag & ~(CSIZE | PARENB | CSTOPB | CRTSCTS)) | CS8 | CLOCAL | CREAD;
	tio.c_cc[VMIN] = 0;
	tio.c_cc[VTIME] = 0;
	if (tcsetattr(fd, TCSANOW, &tio) < 0) {
		perror("tcsetattr");
		close(fd);
		return -1;
	}
	tcflush(fd, TCIOFLUSH);
	return fd;
}

static int write_byte(int fd, uint8_t b)
{
	return (write(fd, &b, 1) == 1) ? 0 : -1;
}

static int read_byte(int fd, uint8_t *out, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int r = poll(&pfd, 1, timeout_ms);
	if (r <= 0)
		return r;
	ssize_t n = read(fd, out, 1);
	return (n == 1) ? 1 : -1;
}

static int send_cmd(int fd, uint8_t func_id, const uint8_t *args, size_t arg_len,
		    uint8_t *resp, size_t resp_cap, size_t *resp_len)
{
	uint8_t frame[64];
	if (arg_len + 5 > sizeof(frame))
		return -1;
	frame[0] = SOF;
	frame[1] = (uint8_t)(arg_len + 3);
	frame[2] = 0x00; /* REQ */
	frame[3] = func_id;
	if (arg_len)
		memcpy(frame + 4, args, arg_len);
	uint8_t csum = 0xff;
	for (size_t i = 1; i < 4 + arg_len; i++)
		csum ^= frame[i];
	frame[4 + arg_len] = csum;

	if (write(fd, frame, 5 + arg_len) != (ssize_t)(5 + arg_len))
		return -1;

	/* Wait for ACK and response SOF frame */
	int got_ack = 0;
	for (int tries = 0; tries < 64; tries++) {
		uint8_t b = 0;
		int r = read_byte(fd, &b, 500);
		if (r <= 0)
			return -1;
		if (b == ACK) {
			got_ack = 1;
			continue;
		}
		if (b == NAK || b == CAN) {
			/* Re-send once on CAN */
			if (b == CAN && !got_ack)
				(void)write_byte(fd, ACK);
			continue;
		}
		if (b == SOF) {
			uint8_t flen = 0;
			if (read_byte(fd, &flen, 200) <= 0 || flen < 3 || flen > resp_cap)
				return -1;
			uint8_t buf[256];
			buf[0] = flen;
			for (int i = 0; i < flen; i++) {
				if (read_byte(fd, &buf[1 + i], 200) <= 0)
					return -1;
			}
			uint8_t x = 0xff;
			for (int i = 0; i < flen; i++)
				x ^= buf[i];
			(void)write_byte(fd, (x == buf[flen]) ? ACK : NAK);
			if (x != buf[flen])
				continue;
			if (buf[1] == 0x01 && buf[2] == func_id) {
				*resp_len = (size_t)(flen - 3);
				memcpy(resp, buf + 3, *resp_len);
				return 0;
			}
		}
	}
	return -1;
}

int main(int argc, char **argv)
{
	const char *dev = (argc > 1) ? argv[1] : "/dev/ttyHS0";
	int fd = open_serial(dev);
	if (fd < 0)
		return 1;

	/* Send NAK to synchronize SerialAPI state machine */
	(void)write_byte(fd, NAK);
	usleep(50000);
	tcflush(fd, TCIFLUSH);

	uint8_t resp[256];
	size_t rlen = 0;

	/* 1. FUNC_ID_ZW_GET_VERSION (0x15) */
	if (send_cmd(fd, 0x15, NULL, 0, resp, sizeof(resp), &rlen) == 0 && rlen >= 13) {
		char ver[16];
		memcpy(ver, resp, 12);
		ver[12] = '\0';
		printf("Z-Wave Version       : %s (lib_type=0x%02x)\n", ver, resp[12]);
	} else {
		fprintf(stderr, "ZW_GET_VERSION failed on %s\n", dev);
		close(fd);
		return 1;
	}

	/* 2. FUNC_ID_MEMORY_GET_ID (0x20) */
	if (send_cmd(fd, 0x20, NULL, 0, resp, sizeof(resp), &rlen) == 0 && rlen >= 5) {
		uint32_t home_id = ((uint32_t)resp[0] << 24) | ((uint32_t)resp[1] << 16) |
				   ((uint32_t)resp[2] << 8) | resp[3];
		printf("Z-Wave HomeID/NodeID : 0x%08x / node %u\n", home_id, resp[4]);
	}

	/* 3. FUNC_ID_SERIAL_API_GET_CAPABILITIES (0x07) */
	if (send_cmd(fd, 0x07, NULL, 0, resp, sizeof(resp), &rlen) == 0 && rlen >= 8) {
		uint16_t mfg  = ((uint16_t)resp[2] << 8) | resp[3];
		uint16_t type = ((uint16_t)resp[4] << 8) | resp[5];
		uint16_t prod = ((uint16_t)resp[6] << 8) | resp[7];
		printf("SerialAPI            : v%u.%u mfg=0x%04x type=0x%04x prod=0x%04x\n",
		       resp[0], resp[1], mfg, type, prod);
	}

	/* 4. FUNC_ID_SERIAL_API_GET_INIT_DATA (0x02) */
	if (send_cmd(fd, 0x02, NULL, 0, resp, sizeof(resp), &rlen) == 0 && rlen >= 3) {
		uint8_t nbytes = resp[2];
		if (rlen >= (size_t)(3 + nbytes + 2)) {
			uint8_t chip_type = resp[3 + nbytes];
			uint8_t chip_ver  = resp[3 + nbytes + 1];
			printf("Z-Wave Chip          : type=0x%02x (%s) rev=0x%02x (init_ver=%u caps=0x%02x)\n",
			       chip_type, (chip_type == 0x07) ? "ZGM130S / 700-series" : "Z-Wave",
			       chip_ver, resp[0], resp[1]);
		}
	}

	close(fd);
	return 0;
}
