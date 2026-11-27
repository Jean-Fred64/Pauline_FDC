/*
//
// Pauline UDP Binary Bridge for AlignTesterDiag (Milestone 1)
//
// Listens on UDP port 9000 for Little-Endian binary mechanical commands
// (LOCK_HW, UNLOCK_HW, SELECT_DRIVE, MOTOR, RECALIBRATE, SEEK, READ_TRK00)
// and dispatches them exclusively through the public API of fpga.h.
//
*/

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "libhxcfe.h"
#include "fpga.h"
#include "udp_bridge.h"

#define UDP_HEADER_LEN        7
#define UDP_RESPONSE_LEN      9
#define UDP_RX_BUF_SIZE       64
#define UDP_LOCK_TIMEOUT_SEC  60
#define UDP_DEFAULT_MAX_TRACK 83

static pthread_mutex_t g_hw_lock_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_hw_locked = 0;
static struct sockaddr_in g_lock_owner;
static time_t g_last_activity = 0;

static int g_current_drive = 0;
static int g_current_side = 0;
static int g_motor_on = 0;
static int g_drive_selected = 0;

static uint32_t read_le32(const uint8_t * p)
{
	return ((uint32_t)p[0]) |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint16_t read_le16(const uint8_t * p)
{
	return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
}

static void write_le32(uint8_t * p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
	p[2] = (uint8_t)((v >> 16) & 0xFFu);
	p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void write_le16(uint8_t * p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static int same_peer_ip(const struct sockaddr_in * a, const struct sockaddr_in * b)
{
	return a->sin_addr.s_addr == b->sin_addr.s_addr;
}

static void release_hw_locked(fpga_state * state)
{
	if (!g_hw_locked)
		return;

	if (state)
	{
		if (g_motor_on)
		{
			floppy_ctrl_motor(state, g_current_drive, 0);
			g_motor_on = 0;
		}
		if (g_drive_selected)
		{
			floppy_ctrl_select_drive(state, g_current_drive, 0);
			g_drive_selected = 0;
		}
	}

	g_hw_locked = 0;
	memset(&g_lock_owner, 0, sizeof(g_lock_owner));
	g_last_activity = 0;
}

static void check_lock_timeout_locked(fpga_state * state, time_t now)
{
	if (g_hw_locked && (now - g_last_activity) > UDP_LOCK_TIMEOUT_SEC)
	{
		printf("[udp_bridge] Hardware lock timed out after %ds of inactivity, releasing.\n",
		       UDP_LOCK_TIMEOUT_SEC);
		release_hw_locked(state);
	}
}

static void send_response(
	int sockfd,
	const struct sockaddr_in * peer,
	socklen_t peer_len,
	uint16_t seq,
	uint8_t opcode,
	uint8_t status,
	uint8_t value)
{
	uint8_t resp[UDP_RESPONSE_LEN];

	write_le32(&resp[0], UDP_BRIDGE_MAGIC);
	write_le16(&resp[4], seq);
	resp[6] = opcode;
	resp[7] = status;
	resp[8] = value;

	sendto(sockfd, resp, sizeof(resp), 0, (const struct sockaddr *)peer, peer_len);
}

int udp_bridge_is_hw_locked(void)
{
	int locked;

	pthread_mutex_lock(&g_hw_lock_mutex);
	locked = g_hw_locked;
	pthread_mutex_unlock(&g_hw_lock_mutex);

	return locked;
}

static void handle_udp_packet(
	int sockfd,
	fpga_state * state,
	const uint8_t * buf,
	ssize_t len,
	const struct sockaddr_in * peer,
	socklen_t peer_len)
{
	uint32_t magic;
	uint16_t seq;
	uint8_t opcode;
	uint8_t status = UDP_STATUS_OK;
	uint8_t value = 0;
	time_t now;

	if (len < UDP_HEADER_LEN)
		return;

	magic = read_le32(&buf[0]);
	if (magic != UDP_BRIDGE_MAGIC)
		return;

	seq = read_le16(&buf[4]);
	opcode = buf[6];
	now = time(NULL);

	pthread_mutex_lock(&g_hw_lock_mutex);
	check_lock_timeout_locked(state, now);

	if (!state)
	{
		status = UDP_STATUS_ERR_HW_FAIL;
		pthread_mutex_unlock(&g_hw_lock_mutex);
		send_response(sockfd, peer, peer_len, seq, opcode, status, 0);
		return;
	}

	switch (opcode)
	{
		case UDP_CMD_LOCK_HW:
		{
			if (g_hw_locked && !same_peer_ip(&g_lock_owner, peer))
			{
				status = UDP_STATUS_ERR_LOCKED;
				value = 0;
			}
			else
			{
				g_hw_locked = 1;
				g_lock_owner = *peer;
				g_last_activity = now;
				status = UDP_STATUS_OK;
				value = UDP_BRIDGE_PROTO_VERSION;
				printf("[udp_bridge] LOCK_HW acquired by %s:%u\n",
				       inet_ntoa(peer->sin_addr), ntohs(peer->sin_port));
			}
			break;
		}

		case UDP_CMD_UNLOCK_HW:
		{
			if (!g_hw_locked)
			{
				status = UDP_STATUS_OK;
				value = 0;
			}
			else if (!same_peer_ip(&g_lock_owner, peer))
			{
				status = UDP_STATUS_ERR_LOCKED;
				value = 0;
			}
			else
			{
				printf("[udp_bridge] UNLOCK_HW by %s:%u\n",
				       inet_ntoa(peer->sin_addr), ntohs(peer->sin_port));
				release_hw_locked(state);
				status = UDP_STATUS_OK;
				value = 0;
			}
			break;
		}

		case UDP_CMD_SELECT_DRIVE:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				status = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				break;
			}
			if (len < UDP_HEADER_LEN + 2)
			{
				status = UDP_STATUS_ERR_BAD_PARAM;
				break;
			}

			int drive = (int)buf[7];
			int side = buf[8] ? 1 : 0;

			if (drive < 0 || drive >= MAX_DRIVES)
			{
				status = UDP_STATUS_ERR_BAD_PARAM;
				break;
			}

			if (g_drive_selected && g_current_drive != drive)
			{
				if (g_motor_on)
				{
					floppy_ctrl_motor(state, g_current_drive, 0);
					g_motor_on = 0;
				}
				floppy_ctrl_select_drive(state, g_current_drive, 0);
			}

			g_current_drive = drive;
			g_current_side = side;
			floppy_ctrl_select_drive(state, g_current_drive, 1);
			floppy_ctrl_side(state, g_current_drive, g_current_side);
			g_drive_selected = 1;
			g_last_activity = now;
			status = UDP_STATUS_OK;
			value = 0;
			break;
		}

		case UDP_CMD_MOTOR:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				status = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				break;
			}
			if (len < UDP_HEADER_LEN + 1)
			{
				status = UDP_STATUS_ERR_BAD_PARAM;
				break;
			}

			int on = buf[7] ? 1 : 0;
			floppy_ctrl_motor(state, g_current_drive, on);
			g_motor_on = on;
			g_last_activity = now;
			status = UDP_STATUS_OK;
			value = (uint8_t)on;
			break;
		}

		case UDP_CMD_RECALIBRATE:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				status = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				break;
			}

			int ret = floppy_head_recalibrate(state, g_current_drive);
			int trk00 = floppy_head_at_track00(state, g_current_drive);
			g_last_activity = now;

			if (ret < 0)
			{
				status = UDP_STATUS_ERR_HW_FAIL;
				value = trk00 ? 1 : 0;
			}
			else
			{
				status = UDP_STATUS_OK;
				value = trk00 ? 1 : 0;
			}
			break;
		}

		case UDP_CMD_SEEK:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				status = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				break;
			}
			if (len < UDP_HEADER_LEN + 1)
			{
				status = UDP_STATUS_ERR_BAD_PARAM;
				break;
			}

			int target_track = (int)buf[7];
			int max_steps = state->drive_max_steps[g_current_drive];
			if (max_steps <= 0)
				max_steps = UDP_DEFAULT_MAX_TRACK;
			if (target_track > max_steps)
				target_track = max_steps;

			int cur_track = state->drive_current_head_position[g_current_drive];
			if (cur_track < 0)
				cur_track = 0;

			if (target_track == 0)
			{
				if (!floppy_head_at_track00(state, g_current_drive))
				{
					floppy_head_recalibrate(state, g_current_drive);
				}
				else
				{
					state->drive_current_head_position[g_current_drive] = 0;
				}
			}
			else if (target_track > cur_track)
			{
				floppy_ctrl_move_head(state, 1, target_track - cur_track, g_current_drive);
			}
			else if (target_track < cur_track)
			{
				floppy_ctrl_move_head(state, 0, cur_track - target_track, g_current_drive);
			}

			int trk00 = floppy_head_at_track00(state, g_current_drive);
			g_last_activity = now;
			status = UDP_STATUS_OK;
			value = trk00 ? 1 : 0;
			break;
		}

		case UDP_CMD_READ_TRK00:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				status = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				break;
			}

			int trk00 = floppy_head_at_track00(state, g_current_drive);
			g_last_activity = now;
			status = UDP_STATUS_OK;
			value = trk00 ? 1 : 0;
			break;
		}

		default:
			status = UDP_STATUS_ERR_BAD_CMD;
			value = 0;
			break;
	}

	pthread_mutex_unlock(&g_hw_lock_mutex);
	send_response(sockfd, peer, peer_len, seq, opcode, status, value);
}

static void * udp_bridge_thread(void * arg)
{
	fpga_state * state = (fpga_state *)arg;
	int sockfd;
	int optval = 1;
	struct sockaddr_in server_addr;
	struct timeval tv;

	sockfd = socket(AF_INET, SOCK_DGRAM, 0);
	if (sockfd < 0)
	{
		perror("[udp_bridge] socket() failed");
		return NULL;
	}

	setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval));

	/* Periodic wake-up so stale locks are released even if no new packets arrive */
	tv.tv_sec = 5;
	tv.tv_usec = 0;
	setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	memset(&server_addr, 0, sizeof(server_addr));
	server_addr.sin_family = AF_INET;
	server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
	server_addr.sin_port = htons(UDP_BRIDGE_DEFAULT_PORT);

	if (bind(sockfd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0)
	{
		perror("[udp_bridge] bind(UDP 9000) failed");
		close(sockfd);
		return NULL;
	}

	printf("[udp_bridge] Listening on UDP port %d (protocol v%d)\n",
	       UDP_BRIDGE_DEFAULT_PORT, UDP_BRIDGE_PROTO_VERSION);

	for (;;)
	{
		uint8_t buf[UDP_RX_BUF_SIZE];
		struct sockaddr_in peer;
		socklen_t peer_len = sizeof(peer);
		ssize_t n = recvfrom(sockfd, buf, sizeof(buf), 0, (struct sockaddr *)&peer, &peer_len);

		if (n < 0)
		{
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			{
				pthread_mutex_lock(&g_hw_lock_mutex);
				check_lock_timeout_locked(state, time(NULL));
				pthread_mutex_unlock(&g_hw_lock_mutex);
				continue;
			}
			continue;
		}

		handle_udp_packet(sockfd, state, buf, n, &peer, peer_len);
	}

	close(sockfd);
	return NULL;
}

int udp_bridge_start(void * fpga)
{
	fpga_state * state = (fpga_state *)fpga;
	pthread_t tid;
	pthread_attr_t attr;

	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

	if (pthread_create(&tid, &attr, udp_bridge_thread, (void *)state) != 0)
	{
		printf("[udp_bridge] Error: cannot create UDP bridge thread!\n");
		pthread_attr_destroy(&attr);
		return -1;
	}

	pthread_attr_destroy(&attr);
	return 0;
}
