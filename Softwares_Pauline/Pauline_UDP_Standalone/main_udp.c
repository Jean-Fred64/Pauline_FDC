/*
 * pauline_udp - Standalone UDP v1 Hardware Bridge for Pauline (DE10-Nano)
 *
 * Zero external dependencies (linked only against libc and libpthread).
 * Maps the Lightweight HPS-to-FPGA bridge at physical address 0xFF200000
 * and the DDR3 flux DMA buffer at 0x20000000 (512 MB) via /dev/mem, and
 * exposes the Little-Endian binary UDP v1 protocol on port 9000 for
 * AlignTesterDiag.
 *
 * Wire format (Little-Endian, matches AlignTesterDiag src/backend/pauline.rs):
 *   Request  (7+ bytes): magic(u32=0x504C4E01) | seq(u16) | opcode(u8) | payload...
 *   Control Response (9 bytes):
 *     magic(u32) | seq(u16) | opcode(u8) | status(u8) | value(u8)
 *   Flux Chunk Response (26 + payload_len <= 1386 bytes, opcode=0x20, status=0x00):
 *     magic(u32) | req_seq(u16) | opcode(u8) | status(u8) |
 *     seq_id(u16) | total_chunks(u16) | uncompressed_size(u32) |
 *     payload_len(u16) | crc32(u32) | sample_rate_hz(u32) | payload[payload_len]
 */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "lz4.h"

/* -------------------------------------------------------------------------
 * FPGA Hardware Definitions (from Pauline_control/inc/fpga.h & src/fpga.c)
 * ------------------------------------------------------------------------- */
#define FPGA_REG_BASE          0xFF200000UL
#define FPGA_REG_SIZE          4096UL
#define FPGA_CLOCK_HZ          50000000U

/* DDR3 Flux DMA buffer (from Pauline_control/inc/fpga.h: DUMP_IMAGE_BASE) */
#define DUMP_IMAGE_BASE        (512UL * 1024UL * 1024UL) /* 0x20000000 */
#define DUMP_MAX_BUFFER_SIZE   (16UL * 1024UL * 1024UL)  /* 16 MB (~1.34s @ 50MHz) */
#define DUMP_MIN_BUFFER_SIZE   (64UL * 1024UL)
#define DUMP_BYTES_PER_MS      12500U                    /* (50MHz / 16) * 4 / 1000 */

#define MAX_DRIVES             4
#define DEFAULT_STEP_RATE_US   3000U    /* 3 ms default (standard 3.5" drives) */
#define DEFAULT_STEP_WIDTH_US  8U       /* 8 us step pulse width */
#define HEAD_SETTLE_US         15000U   /* 15 ms head settle after effective cylinder change */
#define HEAD_SWITCH_SETTLE_US  100U     /* 100 us electronic settle on Head 0 <-> Head 1 */
#define RECALIBRATE_MAX_STEPS  85
#define INDEX_DEBOUNCE_TICKS   500000U  /* 10 ms @ 50 MHz software debounce on INDEX */
#define DEFAULT_MAX_TRACK      83

/* Bus wiring modes */
#define BUS_MODE_SHUGART       0
#define BUS_MODE_IBM_PC        1

/* floppy_ctrl_control (word offset 0x23) bit masks */
#define CTRL_BIT_DS0           (1u << 0)  /* Pin 10 / MOTEA */
#define CTRL_BIT_DS1           (1u << 1)  /* Pin 12 / DRVSB */
#define CTRL_BIT_DS2           (1u << 2)  /* Pin 14 / DRVSA */
#define CTRL_BIT_DS3           (1u << 3)  /* Pin 6  */
#define CTRL_BIT_MOTON         (1u << 4)  /* Pin 16 / MOTEB */
#define CTRL_BIT_SIDE1         (1u << 5)  /* Side select (0=Side 0, 1=Side 1) */
#define CTRL_BIT_TRK00         (1u << 6)  /* Input: Track 00 sensor */
#define CTRL_BIT_DATA          (1u << 7)  /* Input: Read data */
#define CTRL_BIT_WPT           (1u << 8)  /* Input: Write protect */
#define CTRL_BIT_INDEX         (1u << 9)  /* Input: Index pulse */
#define CTRL_BIT_PIN02         (1u << 10) /* Input: Pin 02 */
#define CTRL_BIT_PIN34         (1u << 11) /* Input: Pin 34 */
#define CTRL_MASK_ALL_OUT      (CTRL_BIT_DS0 | CTRL_BIT_DS1 | CTRL_BIT_DS2 | \
                                CTRL_BIT_DS3 | CTRL_BIT_MOTON | CTRL_BIT_SIDE1)

/* floppy_ctrl_control dump/write control bits (word offset 0x23) */
#define CTRL_DUMP_START        (1u << 20) /* 1 = Read/Dump mode (DDR3 write from RDATA) */
#define CTRL_DUMP_ARM          (1u << 21) /* Arm bit (legacy Pauline_control + write two-key) */
#define CTRL_DUMP_25MHZ        (1u << 22) /* 0 = 50 MHz, 1 = 25 MHz */
#define CTRL_DUMP_IGNORE_INDEX (1u << 23) /* 0 = wait for index, 1 = immediate */
#define CTRL_WRITE_ENABLE      (1u << 25) /* 1 = Write mode (WGATE/WDATA; requires ARM=1, START=0) */

/* control_reg bits */
#define CONTROL_REG_DUMPER_EN  0x00004010u /* bit 4: dumper enable, bit 14: dump read fifos */
#define CONTROL_REG_READ_FIFOS 0x00008000u /* bit 15: enable read fifos */
#define CONTROL_REG_DIRECT_IO  (1u << 30)  /* bit 30: direct IO / test mode */

/* floppy_port_io direct-mode output bits (active-low in direct mode) */
#define FLOPPY_IO_BIT_WDATA    (1u << 11)
#define FLOPPY_IO_BIT_WGATE    (1u << 12)

/* floppy_done bits (word offset 0x2B) */
#define FLOPPY_DONE_DUMP_OK    (1u << 4)
#define FLOPPY_DONE_IDX_TMO    (1u << 5)
#define FLOPPY_DONE_POP_EMPTY  (1u << 20) /* channel 4 pop_fifo_in empty (write FIFO drained) */

/* dump_in_mux_sel_* channel sources (from Pauline_control/inc/fpga.h) */
#define DUMP_MUX_SEL_NONE           0u
#define DUMP_MUX_SEL_FLOPPY_O_SEL0  1u
#define DUMP_MUX_SEL_FLOPPY_O_MTON  5u
#define DUMP_MUX_SEL_FLOPPY_O_STEP  6u
#define DUMP_MUX_SEL_FLOPPY_O_DIR   7u
#define DUMP_MUX_SEL_FLOPPY_O_SIDE1 8u
#define DUMP_MUX_SEL_FLOPPY_I_INDEX 9u
#define DUMP_MUX_SEL_FLOPPY_I_PIN02 10u
#define DUMP_MUX_SEL_FLOPPY_I_PIN34 11u
#define DUMP_MUX_SEL_FLOPPY_I_WPT   12u
#define DUMP_MUX_SEL_FLOPPY_I_DATA  13u
#define DUMP_MUX_SEL_EXT_I_IO       30u

/* floppy_ctrl_headmove (word offset 0x25) bit fields */
#define HEADMOVE_START_BUSY    (1u << 16)
#define HEADMOVE_DIR_IN        (1u << 17) /* 1 = step IN (trk++), 0 = step OUT (trk--) */
#define HEADMOVE_STEPS_MASK    0x1FFu

/* Exact register layout matching Softwares_Pauline/Pauline_control/inc/fpga.h */
#pragma pack(1)
typedef struct {
	volatile uint32_t control_reg;                /* 0x00 */
	volatile uint32_t image_base_address_reg[4];  /* 0x01..0x04 */
	volatile uint32_t image_track_size_reg[4];    /* 0x05..0x08 */
	volatile uint32_t in_signal_polarity_reg;     /* 0x09 */
	volatile uint32_t out_signal_polarity_reg;    /* 0x0A */
	volatile uint32_t image_max_track_reg[4];     /* 0x0B..0x0E */
	volatile uint32_t cur_track_base_address;     /* 0x0F */
	volatile uint32_t address_offset;             /* 0x10 */
	volatile uint32_t RFU_0;                      /* 0x11 */
	volatile uint32_t RFU_1;                      /* 0x12 */
	volatile uint32_t RFU_2;                      /* 0x13 */
	volatile uint32_t drive_config[4];            /* 0x14..0x17 */
	volatile uint32_t drv_index_len[4];           /* 0x18..0x1B */
	volatile uint32_t drv_track_index_start[4];   /* 0x1C..0x1F */
	volatile uint32_t drv0_qdstopmotor_len;       /* 0x20 */
	volatile uint32_t drv0_qdstopmotor_start;     /* 0x21 */
	volatile uint32_t test_reg;                   /* 0x22 */
	volatile uint32_t floppy_ctrl_control;        /* 0x23 */
	volatile uint32_t floppy_ctrl_steprate;       /* 0x24 */
	volatile uint32_t floppy_ctrl_headmove;       /* 0x25 */
	volatile uint32_t floppy_ctrl_curtrack;       /* 0x26 */
	volatile uint32_t floppy_dump_base_address;   /* 0x27 */
	volatile uint32_t floppy_dump_buffer_size;    /* 0x28 */
	volatile uint32_t floppy_dump_cur_track_offset;/* 0x29 */
	volatile uint32_t floppy_continuous_mode;     /* 0x2A */
	volatile uint32_t floppy_done;                /* 0x2B */
	volatile uint32_t floppy_track_pos[4];        /* 0x2C..0x2F */
	volatile uint32_t floppy_track_offset[4];     /* 0x30..0x33 */
	volatile uint32_t dump_delay_value;           /* 0x34 */
	volatile uint32_t dump_timeout_value;         /* 0x35 */
	volatile uint32_t dma_pop_fifos_empty_event[5];/* 0x36..0x3A */
	volatile uint32_t dma_push_fifos_full_event[5];/* 0x3B..0x3F */
	volatile uint32_t gpio_reg;                   /* 0x40 */
	volatile uint32_t gpio_oe_reg;                /* 0x41 */
	volatile uint32_t gpio_in_reg;                /* 0x42 */
	volatile uint32_t gpio_extra_out;             /* 0x43 */
	volatile uint32_t floppy_port_io;             /* 0x44 */
	volatile uint32_t host_port_io;               /* 0x45 */
	volatile uint32_t dump_in_mux_sel_3_0;        /* 0x46 */
	volatile uint32_t dump_in_mux_sel_7_4;        /* 0x47 */
	volatile uint32_t dump_in_mux_sel_11_8;       /* 0x48 */
	volatile uint32_t dump_in_mux_sel_15_12;      /* 0x49 */
	volatile uint32_t dump_in_mux_sel_19_16;      /* 0x4A */
	volatile uint32_t floppy_port_glitch_filter;  /* 0x4B */
	volatile uint32_t host_port_glitch_filter;    /* 0x4C */
	volatile uint32_t io_port_glitch_filter;      /* 0x4D */
	volatile uint32_t invert_io_conf;             /* 0x4E */
	volatile uint32_t sound_period;               /* 0x4F */
	volatile uint32_t step_signal_width;          /* 0x50 */
	volatile uint32_t step_phases_width;          /* 0x51 */
	volatile uint32_t step_phases_stop_width;     /* 0x52 */
} floppy_ip_regs;
#pragma pack()

/* -------------------------------------------------------------------------
 * UDP v1 Protocol Definitions
 * ------------------------------------------------------------------------- */
#define UDP_BRIDGE_DEFAULT_PORT   9000
#define UDP_BRIDGE_MAGIC          0x504C4E01u /* "PLN\x01" Little-Endian */
#define UDP_BRIDGE_PROTO_VERSION  0x01

#define UDP_CMD_LOCK_HW           0x01
#define UDP_CMD_UNLOCK_HW         0x02
#define UDP_CMD_SELECT_DRIVE      0x10 /* payload: [drive, side] | [drive, side, bus_mode] | [drive, side, bus_mode, step_delay_us(u16 LE)] */
#define UDP_CMD_MOTOR             0x11
#define UDP_CMD_RECALIBRATE       0x12
#define UDP_CMD_SEEK              0x13
#define UDP_CMD_READ_TRK00        0x14
#define UDP_CMD_GET_STATUS        0x15 /* Bitmask: b0=TRK00, b1=INDEX, b2=WPT, b3=MOTOR, b4=SIDE, b5=LOCKED */
#define UDP_CMD_PANIC_RESET       0x16 /* Immediate WGATE off + motor off + side 0 + reset write session */
#define UDP_CMD_READ_FLUX         0x20 /* payload: [revs(u8), duration_ms(u16 LE)] -> LZ4 chunked stream */
#define UDP_CMD_WRITE_FLUX        0x21 /* payload: [session_id(u16), uncomp_len(u32), cue(u8), term(u8), flags(u8)] */
#define UDP_CMD_WRITE_FLUX_CHUNK  0x22 /* payload: [session_id(u16), seq(u16), total(u16), off(u32), len(u16), crc32(u32)] + LZ4 */

#define UDP_STATUS_OK                0x00
#define UDP_STATUS_ERR_BAD_CMD       0x01
#define UDP_STATUS_ERR_LOCKED        0x02
#define UDP_STATUS_ERR_NOT_LOCKED    0x03
#define UDP_STATUS_ERR_HW_FAIL       0x04
#define UDP_STATUS_ERR_BAD_PARAM     0x05
#define UDP_STATUS_ERR_WPROT         0x06
#define UDP_STATUS_ERR_MISSING_CHUNK 0x07
#define UDP_STATUS_ERR_CRC           0x08
#define UDP_STATUS_ERR_LZ4           0x09
#define UDP_STATUS_ERR_TIMEOUT       0x0A

#define UDP_HEADER_LEN            7
#define UDP_RESPONSE_LEN          9
#define UDP_WRITE_RESP_LEN        16
#define UDP_WRITE_CHUNK_HDR_LEN   16   /* 2+2+2+4+2+4 bytes after UDP_HEADER_LEN */
#define UDP_WRITE_FLUX_PARAM_LEN  9    /* 2+4+1+1+1 bytes after UDP_HEADER_LEN */
#define UDP_FLUX_HDR_LEN          26
#define UDP_FLUX_MAX_PAYLOAD      1360 /* 26 + 1360 = 1386 bytes <= 1400 MTU */
#define UDP_RX_BUF_SIZE           2048 /* Must accommodate 0x22 write chunks */
#define UDP_LOCK_TIMEOUT_SEC      60

/* Write flux constants & safety limits */
#define WRITE_FLUX_MAX_COMP_SIZE  (512u * 1024u)       /* 512 KB max compressed buffer */
#define WRITE_FLUX_MAX_RAW_SIZE   (2u * 1024u * 1024u) /* 2 MB max uncompressed stream */
#define WRITE_FLUX_MAX_CHUNKS     512u                 /* 512 * 1200B > 512 KB */
#define WRITE_FLUX_TIMEOUT_US     600000ULL            /* Strict 600 ms hardware/software WGATE guard */
#define WRITE_FLAG_DC_ERASE       0x01u                /* DC erase mode: uncomp_len = 50 MHz ticks */

/* Compact uncompressed flux stream opcodes (before LZ4 compression) */
#define FLUX_OP_END               0x00
#define FLUX_OP_DELTA_U16         0xFA /* + u16 LE ticks @ 50 MHz */
#define FLUX_OP_DELTA_U32         0xFB /* + u32 LE ticks @ 50 MHz */
#define FLUX_OP_INDEX             0xFC /* + u32 LE timestamp @ 50 MHz */

/* -------------------------------------------------------------------------
 * Standalone FPGA Context
 * ------------------------------------------------------------------------- */
typedef struct {
	int             mem_fd;
	void           *mmap_base;
	size_t          mmap_len;
	floppy_ip_regs *regs;

	void           *dump_mmap_base;
	size_t          dump_mmap_len;
	uint16_t       *dump_buf;

	int             bus_mode; /* 0 = Shugart, 1 = IBM PC */
	uint32_t        drive_sel_mask[MAX_DRIVES];
	uint32_t        drive_mot_mask[MAX_DRIVES];
	int             drive_max_steps[MAX_DRIVES];
	int             drive_cur_track[MAX_DRIVES];
	unsigned int    step_rate_us;

	pthread_mutex_t io_mutex;
} fpga_ctx;

/* Global run flag and async-signal-safe FPGA pointer for SIGINT/SIGTERM WGATE cutoff */
static volatile sig_atomic_t g_running = 1;
static fpga_ctx *volatile g_sig_fpga_ctx = NULL;

/* Pre-allocated write-flux chunk reassembly session (max 512 KB compressed) */
typedef struct {
	int      active;
	uint16_t session_id;
	uint16_t total_chunks;
	uint32_t comp_len;
	uint8_t  chunk_bitmap[WRITE_FLUX_MAX_CHUNKS / 8u];
	uint8_t  comp_buf[WRITE_FLUX_MAX_COMP_SIZE];
} write_flux_session_t;

static write_flux_session_t g_write_session;

/* Lock / session state */
static pthread_mutex_t    g_lock_mutex     = PTHREAD_MUTEX_INITIALIZER;
static int                g_hw_locked      = 0;
static struct sockaddr_in g_lock_owner;
static time_t             g_last_activity  = 0;
static int                g_current_drive  = 0;
static int                g_current_side   = 0;
static int                g_motor_on       = 0;
static int                g_drive_selected = 0;

/* IEEE 802.3 CRC-32 lookup table */
static uint32_t g_crc32_table[256];
static int      g_crc32_ready = 0;

/* -------------------------------------------------------------------------
 * Utilities
 * ------------------------------------------------------------------------- */
static void crc32_init_table(void)
{
	uint32_t i, j;
	for (i = 0; i < 256u; i++)
	{
		uint32_t c = i;
		for (j = 0; j < 8u; j++)
		{
			if (c & 1u)
				c = 0xEDB88320u ^ (c >> 1);
			else
				c >>= 1;
		}
		g_crc32_table[i] = c;
	}
	g_crc32_ready = 1;
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xFFFFFFFFu;
	size_t i;

	if (!g_crc32_ready)
		crc32_init_table();

	for (i = 0; i < len; i++)
		crc = g_crc32_table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);

	return crc ^ 0xFFFFFFFFu;
}

/* Async-signal-safe immediate WGATE & DMA write engine cutoff (no mutex) */
static void fpga_force_wgate_off_nosync(fpga_ctx *ctx)
{
	if (!ctx || !ctx->regs)
		return;

	ctx->regs->floppy_ctrl_control &= ~(CTRL_DUMP_START | CTRL_DUMP_ARM | CTRL_WRITE_ENABLE);
	ctx->regs->control_reg &= ~(CONTROL_REG_DUMPER_EN | CONTROL_REG_DIRECT_IO);
	ctx->regs->floppy_port_io |= (FLOPPY_IO_BIT_WGATE | FLOPPY_IO_BIT_WDATA);
}

static void signal_handler(int sig)
{
	(void)sig;
	fpga_force_wgate_off_nosync(g_sig_fpga_ctx);
	g_running = 0;
}

static uint64_t monotonic_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000ULL) + ((uint64_t)ts.tv_nsec / 1000ULL);
}

static void delay_us(unsigned int us)
{
	while (us > 0)
	{
		unsigned int chunk = (us > 999999u) ? 999999u : us;
		usleep(chunk);
		us -= chunk;
	}
}

static uint32_t us_to_fpga_clk(unsigned int us)
{
	return (uint32_t)(((uint64_t)us * (uint64_t)FPGA_CLOCK_HZ) / 1000000ULL);
}

static uint32_t read_le32(const uint8_t *p)
{
	return ((uint32_t)p[0]) |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint16_t read_le16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
}

static void write_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
	p[2] = (uint8_t)((v >> 16) & 0xFFu);
	p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void write_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static int same_peer_ip(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
	return a->sin_addr.s_addr == b->sin_addr.s_addr;
}

/* -------------------------------------------------------------------------
 * Low-level FPGA /dev/mem Mapping & Register Operations
 * ------------------------------------------------------------------------- */
static void fpga_apply_bus_mode(fpga_ctx *ctx, int bus_mode)
{
	int i;

	ctx->bus_mode = bus_mode ? BUS_MODE_IBM_PC : BUS_MODE_SHUGART;

	if (ctx->bus_mode == BUS_MODE_IBM_PC)
	{
		/* PC straight ribbon: Drive 0 = A: (DRVSA+MOTEA), Drive 1 = B: (DRVSB+MOTEB) */
		ctx->drive_sel_mask[0] = CTRL_BIT_DS2;   /* Pin 14 = DRVSA */
		ctx->drive_mot_mask[0] = CTRL_BIT_DS0;   /* Pin 10 = MOTEA */
		ctx->drive_sel_mask[1] = CTRL_BIT_DS1;   /* Pin 12 = DRVSB */
		ctx->drive_mot_mask[1] = CTRL_BIT_MOTON; /* Pin 16 = MOTEB */
		ctx->drive_sel_mask[2] = CTRL_BIT_DS2;
		ctx->drive_mot_mask[2] = CTRL_BIT_MOTON;
		ctx->drive_sel_mask[3] = CTRL_BIT_DS3;
		ctx->drive_mot_mask[3] = CTRL_BIT_MOTON;
	}
	else
	{
		/* Standard Pauline Shugart bus: DS0..DS3 + common MOTON */
		ctx->drive_sel_mask[0] = CTRL_BIT_DS0;
		ctx->drive_sel_mask[1] = CTRL_BIT_DS1;
		ctx->drive_sel_mask[2] = CTRL_BIT_DS2;
		ctx->drive_sel_mask[3] = CTRL_BIT_DS3;
		for (i = 0; i < MAX_DRIVES; i++)
			ctx->drive_mot_mask[i] = CTRL_BIT_MOTON;
	}
}

static int fpga_init(fpga_ctx *ctx, int bus_mode, unsigned int step_rate_us)
{
	long pagesize;
	off_t page_base;
	off_t page_offset;
	off_t dump_page_base;
	off_t dump_page_offset;
	int i;

	memset(ctx, 0, sizeof(*ctx));
	ctx->mem_fd = -1;
	ctx->step_rate_us = step_rate_us;
	pthread_mutex_init(&ctx->io_mutex, NULL);

	ctx->mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (ctx->mem_fd < 0)
	{
		perror("[pauline_udp] ERROR: cannot open /dev/mem (need root?)");
		return -1;
	}

	pagesize = sysconf(_SC_PAGE_SIZE);
	if (pagesize <= 0)
		pagesize = 4096;

	/* 1. Map Lightweight HPS-to-FPGA bridge registers (0xFF200000) */
	page_base   = (off_t)((FPGA_REG_BASE / (unsigned long)pagesize) * (unsigned long)pagesize);
	page_offset = (off_t)(FPGA_REG_BASE - (unsigned long)page_base);
	ctx->mmap_len = (size_t)page_offset + FPGA_REG_SIZE;

	ctx->mmap_base = mmap(NULL, ctx->mmap_len, PROT_READ | PROT_WRITE,
	                      MAP_SHARED, ctx->mem_fd, page_base);
	if (ctx->mmap_base == MAP_FAILED)
	{
		perror("[pauline_udp] ERROR: mmap(/dev/mem, 0xFF200000) failed");
		close(ctx->mem_fd);
		ctx->mem_fd = -1;
		ctx->mmap_base = NULL;
		return -1;
	}

	ctx->regs = (floppy_ip_regs *)((uint8_t *)ctx->mmap_base + page_offset);

	/* 2. Map DDR3 flux dump buffer (512 MB base, 16 MB window) */
	dump_page_base   = (off_t)((DUMP_IMAGE_BASE / (unsigned long)pagesize) * (unsigned long)pagesize);
	dump_page_offset = (off_t)(DUMP_IMAGE_BASE - (unsigned long)dump_page_base);
	ctx->dump_mmap_len = (size_t)dump_page_offset + DUMP_MAX_BUFFER_SIZE;

	ctx->dump_mmap_base = mmap(NULL, ctx->dump_mmap_len, PROT_READ | PROT_WRITE,
	                           MAP_SHARED, ctx->mem_fd, dump_page_base);
	if (ctx->dump_mmap_base == MAP_FAILED)
	{
		perror("[pauline_udp] ERROR: mmap(/dev/mem, DDR3 DUMP_IMAGE_BASE 0x20000000) failed");
		munmap(ctx->mmap_base, ctx->mmap_len);
		ctx->mmap_base = NULL;
		ctx->regs = NULL;
		close(ctx->mem_fd);
		ctx->mem_fd = -1;
		ctx->dump_mmap_base = NULL;
		return -1;
	}

	ctx->dump_buf = (uint16_t *)((uint8_t *)ctx->dump_mmap_base + dump_page_offset);

	/* Drive select/motor mapping */
	fpga_apply_bus_mode(ctx, bus_mode);

	for (i = 0; i < MAX_DRIVES; i++)
	{
		ctx->drive_max_steps[i] = DEFAULT_MAX_TRACK;
		ctx->drive_cur_track[i] = 0;
	}

	/* Configure generic floppy interface timing, dump input muxes & safe idle state */
	pthread_mutex_lock(&ctx->io_mutex);
	ctx->regs->control_reg = CONTROL_REG_READ_FIFOS;
	ctx->regs->floppy_ctrl_control &= ~(CTRL_MASK_ALL_OUT | CTRL_DUMP_START | CTRL_DUMP_ARM | CTRL_WRITE_ENABLE);
	ctx->regs->in_signal_polarity_reg  = 0x00000000u;
	ctx->regs->out_signal_polarity_reg = 0x00000000u;
	ctx->regs->step_signal_width       = us_to_fpga_clk(DEFAULT_STEP_WIDTH_US);
	ctx->regs->floppy_ctrl_steprate    = ctx->step_rate_us;

	/* Exact dump mux routing from Pauline_control/src/fpga.c reset_fpga() */
	ctx->regs->dump_in_mux_sel_3_0 =
		(DUMP_MUX_SEL_FLOPPY_O_STEP << 24) |
		(DUMP_MUX_SEL_FLOPPY_I_PIN34 << 16) |
		(DUMP_MUX_SEL_FLOPPY_I_PIN02 << 8) |
		(DUMP_MUX_SEL_FLOPPY_I_INDEX << 0);
	ctx->regs->dump_in_mux_sel_7_4 =
		(DUMP_MUX_SEL_FLOPPY_O_SEL0 << 24) |
		(DUMP_MUX_SEL_FLOPPY_O_SIDE1 << 16) |
		(DUMP_MUX_SEL_FLOPPY_I_WPT << 8) |
		(DUMP_MUX_SEL_FLOPPY_O_DIR << 0);
	ctx->regs->dump_in_mux_sel_11_8 =
		(DUMP_MUX_SEL_NONE << 24) |
		(DUMP_MUX_SEL_NONE << 16) |
		(DUMP_MUX_SEL_EXT_I_IO << 8) |
		(DUMP_MUX_SEL_FLOPPY_O_MTON << 0);
	ctx->regs->dump_in_mux_sel_15_12 = 0x00000000u;
	ctx->regs->dump_in_mux_sel_19_16 =
		(DUMP_MUX_SEL_NONE << 24) |
		(DUMP_MUX_SEL_NONE << 16) |
		(DUMP_MUX_SEL_FLOPPY_I_INDEX << 8) |
		(DUMP_MUX_SEL_FLOPPY_I_DATA << 0);

	/* 80ns glitch filter @ 50MHz */
	ctx->regs->floppy_port_glitch_filter = 4u;
	ctx->regs->host_port_glitch_filter   = 4u;
	ctx->regs->io_port_glitch_filter     = 4u;
	ctx->regs->invert_io_conf            = 0u;
	pthread_mutex_unlock(&ctx->io_mutex);

	return 0;
}

/* Immediately de-asserts WGATE and halts the FPGA write/dump DMA engine */
static void fpga_force_wgate_off(fpga_ctx *ctx)
{
	if (!ctx || !ctx->regs)
		return;

	pthread_mutex_lock(&ctx->io_mutex);
	fpga_force_wgate_off_nosync(ctx);
	pthread_mutex_unlock(&ctx->io_mutex);
}

static void fpga_all_off(fpga_ctx *ctx)
{
	if (!ctx || !ctx->regs)
		return;

	pthread_mutex_lock(&ctx->io_mutex);
	fpga_force_wgate_off_nosync(ctx);
	ctx->regs->floppy_ctrl_control &= ~CTRL_MASK_ALL_OUT;
	pthread_mutex_unlock(&ctx->io_mutex);
}

static void fpga_deinit(fpga_ctx *ctx)
{
	if (!ctx)
		return;

	fpga_all_off(ctx);

	if (ctx->dump_mmap_base && ctx->dump_mmap_base != MAP_FAILED)
	{
		munmap(ctx->dump_mmap_base, ctx->dump_mmap_len);
		ctx->dump_mmap_base = NULL;
		ctx->dump_buf = NULL;
	}

	if (ctx->mmap_base && ctx->mmap_base != MAP_FAILED)
	{
		munmap(ctx->mmap_base, ctx->mmap_len);
		ctx->mmap_base = NULL;
		ctx->regs = NULL;
	}

	if (ctx->mem_fd >= 0)
	{
		close(ctx->mem_fd);
		ctx->mem_fd = -1;
	}

	pthread_mutex_destroy(&ctx->io_mutex);
}

static int fpga_read_trk00(fpga_ctx *ctx)
{
	return (ctx->regs->floppy_ctrl_control & CTRL_BIT_TRK00) ? 1 : 0;
}

static int fpga_read_index(fpga_ctx *ctx)
{
	return (ctx->regs->floppy_ctrl_control & CTRL_BIT_INDEX) ? 1 : 0;
}

static int fpga_read_wpt(fpga_ctx *ctx)
{
	return (ctx->regs->floppy_ctrl_control & CTRL_BIT_WPT) ? 1 : 0;
}

static void fpga_select_drive(fpga_ctx *ctx, int drive, int enable)
{
	if (drive < 0 || drive >= MAX_DRIVES)
		return;

	pthread_mutex_lock(&ctx->io_mutex);
	if (enable)
		ctx->regs->floppy_ctrl_control |= ctx->drive_sel_mask[drive];
	else
		ctx->regs->floppy_ctrl_control &= ~ctx->drive_sel_mask[drive];
	pthread_mutex_unlock(&ctx->io_mutex);
}

static void fpga_set_motor(fpga_ctx *ctx, int drive, int enable)
{
	if (drive < 0 || drive >= MAX_DRIVES)
		return;

	pthread_mutex_lock(&ctx->io_mutex);
	if (enable)
		ctx->regs->floppy_ctrl_control |= ctx->drive_mot_mask[drive];
	else
		ctx->regs->floppy_ctrl_control &= ~ctx->drive_mot_mask[drive];
	pthread_mutex_unlock(&ctx->io_mutex);
}

static void fpga_set_side(fpga_ctx *ctx, int side)
{
	pthread_mutex_lock(&ctx->io_mutex);
	if (side)
		ctx->regs->floppy_ctrl_control |= CTRL_BIT_SIDE1;
	else
		ctx->regs->floppy_ctrl_control &= ~CTRL_BIT_SIDE1;
	pthread_mutex_unlock(&ctx->io_mutex);
}

static void fpga_move_head(fpga_ctx *ctx, int dir_in, int steps, int drive)
{
	unsigned int wait_loops = 0;

	if (steps <= 0 || drive < 0 || drive >= MAX_DRIVES)
		return;

	pthread_mutex_lock(&ctx->io_mutex);

	if (fpga_read_trk00(ctx))
		ctx->drive_cur_track[drive] = 0;

	ctx->regs->floppy_ctrl_headmove =
		HEADMOVE_START_BUSY |
		(((uint32_t)(dir_in & 1)) << 17) |
		((uint32_t)steps & HEADMOVE_STEPS_MASK);

	if (dir_in)
	{
		ctx->drive_cur_track[drive] += (steps & (int)HEADMOVE_STEPS_MASK);
	}
	else
	{
		if (ctx->drive_cur_track[drive] > steps)
			ctx->drive_cur_track[drive] -= (steps & (int)HEADMOVE_STEPS_MASK);
		else
			ctx->drive_cur_track[drive] = 0;
	}

	pthread_mutex_unlock(&ctx->io_mutex);

	/* Wait for FPGA hardware stepper FSM to complete (timeout ~5s) */
	while ((ctx->regs->floppy_ctrl_headmove & HEADMOVE_START_BUSY) && wait_loops < 50000u)
	{
		usleep(100);
		wait_loops++;
	}
}

static int fpga_recalibrate(fpga_ctx *ctx, int drive)
{
	int i;

	/* Check TRK00 BEFORE emitting any STEP pulse */
	if (fpga_read_trk00(ctx))
	{
		ctx->drive_cur_track[drive] = 0;
		return 0;
	}

	/* Step outward (max 85 steps) and stop immediately as soon as TRK00 == 1 */
	for (i = 0; i < RECALIBRATE_MAX_STEPS; i++)
	{
		fpga_move_head(ctx, 0, 1, drive);
		delay_us(ctx->step_rate_us);
		if (fpga_read_trk00(ctx))
		{
			ctx->drive_cur_track[drive] = 0;
			delay_us(HEAD_SETTLE_US);
			return 0;
		}
	}

	return -1;
}

/* -------------------------------------------------------------------------
 * 50 MHz DDR3 Flux Capture & Compact Stream Encoding
 * ------------------------------------------------------------------------- */

/*
 * Captures raw 50 MHz flux + IO words into DDR3 via Pauline's FPGA DMA engine.
 * Reproduces Pauline_control/src/fpga.c start_dump() & polling logic.
 *
 * Returns:
 *   0  on success (*out_bytes = captured byte count in ctx->dump_buf)
 *   1  on index timeout (no disk / no index pulse)
 *  -1  on hardware error / DMA timeout
 */
static int fpga_capture_flux_ddr3(
	fpga_ctx *ctx,
	uint32_t capture_bytes,
	int ignore_index,
	uint32_t *out_bytes)
{
	uint32_t done_reg = 0;
	unsigned int elapsed_ms = 0;

	*out_bytes = 0;
	if (!ctx || !ctx->regs || !ctx->dump_buf)
		return -1;

	if (capture_bytes < DUMP_MIN_BUFFER_SIZE)
		capture_bytes = DUMP_MIN_BUFFER_SIZE;
	if (capture_bytes > DUMP_MAX_BUFFER_SIZE)
		capture_bytes = DUMP_MAX_BUFFER_SIZE;
	capture_bytes &= ~3u; /* 4-byte aligned (16-bit data + 16-bit IO) */

	pthread_mutex_lock(&ctx->io_mutex);

	/* Reset dumper state */
	ctx->regs->dump_timeout_value = 2000u * 1000u; /* 2.0 s index wait timeout */
	ctx->regs->dump_delay_value   = 0u;
	ctx->regs->control_reg &= ~CONTROL_REG_DUMPER_EN;
	ctx->regs->floppy_ctrl_control &= ~(CTRL_DUMP_START | CTRL_DUMP_ARM | CTRL_WRITE_ENABLE);

	/* Configure DDR3 DMA target */
	ctx->regs->floppy_dump_base_address = (uint32_t)DUMP_IMAGE_BASE;
	ctx->regs->floppy_dump_buffer_size  = capture_bytes;

	/* Single-shot mode (not continuous ring) */
	ctx->regs->floppy_continuous_mode &= ~0x10u;

	/* Enable dumper & dump read FIFOs */
	ctx->regs->control_reg |= CONTROL_REG_DUMPER_EN;

	/* Select 50 MHz sampling (bit 22 = 0) */
	ctx->regs->floppy_ctrl_control &= ~CTRL_DUMP_25MHZ;

	/* Index sync control (bit 23: 0 = wait for index, 1 = ignore index) */
	if (ignore_index)
		ctx->regs->floppy_ctrl_control |= CTRL_DUMP_IGNORE_INDEX;
	else
		ctx->regs->floppy_ctrl_control &= ~CTRL_DUMP_IGNORE_INDEX;

	/* Arm and trigger DMA acquisition */
	ctx->regs->floppy_ctrl_control |= CTRL_DUMP_ARM;
	usleep(100);
	ctx->regs->floppy_ctrl_control |= CTRL_DUMP_START;

	pthread_mutex_unlock(&ctx->io_mutex);

	/* Wait for FPGA DMA completion or index timeout (max 3.5s safety guard) */
	while (elapsed_ms < 3500u)
	{
		done_reg = ctx->regs->floppy_done;
		if (done_reg & (FLOPPY_DONE_DUMP_OK | FLOPPY_DONE_IDX_TMO))
			break;
		usleep(1000);
		elapsed_ms++;
	}

	/* Disarm dumper cleanly */
	pthread_mutex_lock(&ctx->io_mutex);
	ctx->regs->floppy_ctrl_control &= ~(CTRL_DUMP_START | CTRL_DUMP_ARM | CTRL_WRITE_ENABLE);
	ctx->regs->control_reg &= ~CONTROL_REG_DUMPER_EN;
	pthread_mutex_unlock(&ctx->io_mutex);

	if (done_reg & FLOPPY_DONE_IDX_TMO)
		return 1; /* No index pulse detected within timeout */

	if (done_reg & FLOPPY_DONE_DUMP_OK)
	{
		*out_bytes = capture_bytes;
		return 0;
	}

	return -1;
}

typedef struct {
	uint8_t *data;
	uint32_t len;
	uint32_t cap;
} byte_vec;

static int bvec_reserve(byte_vec *v, uint32_t extra)
{
	if (v->len + extra <= v->cap)
		return 0;

	uint32_t new_cap = (v->cap == 0) ? (256u * 1024u) : v->cap;
	while (new_cap < v->len + extra)
		new_cap *= 2u;

	uint8_t *p = (uint8_t *)realloc(v->data, new_cap);
	if (!p)
		return -1;

	v->data = p;
	v->cap  = new_cap;
	return 0;
}

static inline int bvec_emit_delta(byte_vec *v, uint32_t delta)
{
	if (delta == 0)
		return 0;

	if (delta <= 249u)
	{
		if (bvec_reserve(v, 1u) != 0)
			return -1;
		v->data[v->len++] = (uint8_t)delta;
	}
	else if (delta <= 0xFFFFu)
	{
		if (bvec_reserve(v, 3u) != 0)
			return -1;
		v->data[v->len++] = FLUX_OP_DELTA_U16;
		write_le16(&v->data[v->len], (uint16_t)delta);
		v->len += 2u;
	}
	else
	{
		if (bvec_reserve(v, 5u) != 0)
			return -1;
		v->data[v->len++] = FLUX_OP_DELTA_U32;
		write_le32(&v->data[v->len], delta);
		v->len += 4u;
	}
	return 0;
}

static inline int bvec_emit_index(byte_vec *v, uint32_t ts_50m)
{
	if (bvec_reserve(v, 5u) != 0)
		return -1;
	v->data[v->len++] = FLUX_OP_INDEX;
	write_le32(&v->data[v->len], ts_50m);
	v->len += 4u;
	return 0;
}

/*
 * Extracts 50 MHz flux transition intervals and INDEX rising-edge timestamps
 * from the Pauline DDR3 dump buffer into a compact LZ4-friendly byte stream.
 *
 * DDR3 layout (4 bytes per 16 ticks @ 50 MHz):
 *   word[2*i + 0]: 16-bit DATA samples (bit 15 = earliest, bit 0 = latest)
 *   word[2*i + 1]: 16-bit IO samples   (bit 0 = FLOPPY_I_INDEX per dump_in_mux_sel_3_0)
 */
static int encode_ddr3_flux_stream(
	const uint16_t *ddr3_words,
	uint32_t byte_len,
	uint8_t **out_buf,
	uint32_t *out_len)
{
	uint32_t num_pairs = byte_len / 4u;
	uint32_t i;
	uint32_t last_pulse_tick = 0;
	int has_first_pulse = 0;
	int prev_index = 0;
	uint32_t last_index_tick = 0;
	int has_index = 0;
	byte_vec v;

	memset(&v, 0, sizeof(v));
	if (bvec_reserve(&v, 256u * 1024u) != 0)
		return -1;

	for (i = 0; i < num_pairs; i++)
	{
		uint16_t data_word = ddr3_words[i * 2u];
		uint16_t io_word   = ddr3_words[i * 2u + 1u];
		uint32_t base_tick = i << 4; /* i * 16 */
		int idx_now = (io_word & 0x0001u) ? 1 : 0;

		/* Detect rising edge of hardware INDEX pulse with 10 ms (500,000 ticks @ 50 MHz) debounce */
		if (idx_now && !prev_index)
		{
			if (!has_index || (base_tick - last_index_tick) >= INDEX_DEBOUNCE_TICKS)
			{
				if (bvec_emit_index(&v, base_tick) != 0)
				{
					free(v.data);
					return -1;
				}
				last_index_tick = base_tick;
				has_index = 1;
			}
		}
		prev_index = idx_now;

		/* Fast path: no magnetic flux transition in these 16 ticks */
		if (data_word == 0)
			continue;

		/* Extract all set bits from MSB (bit 15 -> offset 0) to LSB (bit 0 -> offset 15) */
		uint32_t mask = ((uint32_t)data_word) << 16;
		while (mask)
		{
			uint32_t bit_off  = (uint32_t)__builtin_clz(mask);
			uint32_t cur_tick = base_tick + bit_off;

			if (has_first_pulse)
			{
				uint32_t delta = cur_tick - last_pulse_tick;
				if (delta > 0 && bvec_emit_delta(&v, delta) != 0)
				{
					free(v.data);
					return -1;
				}
			}
			else
			{
				has_first_pulse = 1;
				if (cur_tick > 0 && bvec_emit_delta(&v, cur_tick) != 0)
				{
					free(v.data);
					return -1;
				}
			}

			last_pulse_tick = cur_tick;
			mask &= ~(0x80000000u >> bit_off);
		}
	}

	if (bvec_reserve(&v, 1u) != 0)
	{
		free(v.data);
		return -1;
	}
	v.data[v.len++] = FLUX_OP_END;

	*out_buf = v.data;
	*out_len = v.len;
	return 0;
}

static int send_lz4_flux_chunks(
	int sockfd,
	const struct sockaddr_in *peer,
	socklen_t peer_len,
	uint16_t req_seq,
	const uint8_t *raw_stream,
	uint32_t raw_len)
{
	int max_dst = LZ4_compressBound((int)raw_len);
	if (max_dst <= 0)
		return -1;

	uint8_t *lz4_buf = (uint8_t *)malloc((size_t)max_dst);
	if (!lz4_buf)
		return -1;

	int comp_len = LZ4_compress_fast(
		(const char *)raw_stream,
		(char *)lz4_buf,
		(int)raw_len,
		max_dst,
		4);
	if (comp_len <= 0)
	{
		free(lz4_buf);
		return -1;
	}

	uint32_t total_chunks = ((uint32_t)comp_len + UDP_FLUX_MAX_PAYLOAD - 1u) / UDP_FLUX_MAX_PAYLOAD;
	if (total_chunks == 0)
		total_chunks = 1;
	if (total_chunks > 0xFFFFu)
	{
		free(lz4_buf);
		return -1;
	}

	uint8_t pkt[UDP_FLUX_HDR_LEN + UDP_FLUX_MAX_PAYLOAD];
	uint32_t offset = 0;
	uint32_t chunk_idx;

	for (chunk_idx = 0; chunk_idx < total_chunks; chunk_idx++)
	{
		uint32_t rem = (uint32_t)comp_len - offset;
		uint16_t payload_len = (rem > UDP_FLUX_MAX_PAYLOAD) ? (uint16_t)UDP_FLUX_MAX_PAYLOAD : (uint16_t)rem;
		uint32_t crc = crc32_ieee(&lz4_buf[offset], payload_len);

		write_le32(&pkt[0], UDP_BRIDGE_MAGIC);
		write_le16(&pkt[4], req_seq);
		pkt[6] = UDP_CMD_READ_FLUX;
		pkt[7] = UDP_STATUS_OK;
		write_le16(&pkt[8], (uint16_t)chunk_idx);
		write_le16(&pkt[10], (uint16_t)total_chunks);
		write_le32(&pkt[12], raw_len);
		write_le16(&pkt[16], payload_len);
		write_le32(&pkt[18], crc);
		write_le32(&pkt[22], FPGA_CLOCK_HZ);
		memcpy(&pkt[UDP_FLUX_HDR_LEN], &lz4_buf[offset], payload_len);

		sendto(sockfd, pkt, UDP_FLUX_HDR_LEN + payload_len, 0,
		       (const struct sockaddr *)peer, peer_len);

		offset += payload_len;
	}

	free(lz4_buf);
	return 0;
}

/* -------------------------------------------------------------------------
 * 50 MHz DDR3 Flux Write Sequencer (WDATA / WGATE)
 * ------------------------------------------------------------------------- */
static void write_session_reset(void)
{
	g_write_session.active       = 0;
	g_write_session.session_id   = 0;
	g_write_session.total_chunks = 0;
	g_write_session.comp_len     = 0;
	memset(g_write_session.chunk_bitmap, 0, sizeof(g_write_session.chunk_bitmap));
}

static inline void write_bitmap_set(uint16_t idx)
{
	g_write_session.chunk_bitmap[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
}

static inline int write_bitmap_test(uint16_t idx)
{
	return (g_write_session.chunk_bitmap[idx >> 3] & (uint8_t)(1u << (idx & 7u))) != 0;
}

/*
 * Decodes a compact 50 MHz flux stream (same opcodes as CMD_READ_FLUX)
 * into Pauline's FPGA DDR3 write buffer format (4 bytes per 16 ticks @ 50 MHz):
 *   word[2*i + 0]: 16-bit WDATA transition bitmap (bit 15 = earliest, bit 0 = latest)
 *   word[2*i + 1]: 0x0000
 *
 * Returns 0 on success, -1 on invalid stream or buffer overflow.
 */
static int decode_flux_stream_to_ddr3(
	const uint8_t *raw,
	uint32_t raw_len,
	uint16_t *ddr3_words,
	uint32_t max_ddr3_bytes,
	uint32_t *out_ddr3_bytes,
	uint32_t *out_transitions)
{
	uint32_t pos = 0;
	uint64_t total_ticks = 0;
	uint32_t transitions = 0;
	uint64_t max_ticks = ((uint64_t)(max_ddr3_bytes / 4u)) * 16ULL;

	/* Pass 1: compute total tick span to determine exact DDR3 byte length */
	while (pos < raw_len)
	{
		uint8_t op = raw[pos++];
		if (op == FLUX_OP_END)
		{
			break;
		}
		else if (op >= 1u && op <= 249u)
		{
			total_ticks += (uint64_t)op;
			transitions++;
		}
		else if (op == FLUX_OP_DELTA_U16)
		{
			if (pos + 2u > raw_len)
				return -1;
			uint32_t d = (uint32_t)read_le16(&raw[pos]);
			pos += 2u;
			if (d > 0)
			{
				total_ticks += (uint64_t)d;
				transitions++;
			}
		}
		else if (op == FLUX_OP_DELTA_U32)
		{
			if (pos + 4u > raw_len)
				return -1;
			uint32_t d = read_le32(&raw[pos]);
			pos += 4u;
			if (d > 0)
			{
				total_ticks += (uint64_t)d;
				transitions++;
			}
		}
		else if (op == FLUX_OP_INDEX)
		{
			if (pos + 4u > raw_len)
				return -1;
			pos += 4u; /* Ignore index markers on write */
		}
		else
		{
			return -1;
		}
	}

	if (total_ticks == 0 || total_ticks >= max_ticks)
		return -1;

	/* 4 bytes per 16 ticks, rounded up to 512-byte DMA burst boundary (plus trailing silence guard) */
	uint32_t num_pairs = (uint32_t)((total_ticks + 15ULL) / 16ULL) + 16u;
	uint32_t ddr3_bytes = (num_pairs * 4u + 511u) & ~511u;
	if (ddr3_bytes < DUMP_MIN_BUFFER_SIZE)
		ddr3_bytes = DUMP_MIN_BUFFER_SIZE;
	if (ddr3_bytes > max_ddr3_bytes)
		ddr3_bytes = max_ddr3_bytes & ~511u;

	memset(ddr3_words, 0, ddr3_bytes);

	/* Pass 2: populate WDATA pulse bits (MSB bit 15 = tick 0 .. LSB bit 0 = tick 15) */
	pos = 0;
	uint64_t cur_tick = 0;
	uint32_t emitted = 0;
	uint64_t limit_ticks = ((uint64_t)(ddr3_bytes / 4u)) * 16ULL;

	while (pos < raw_len)
	{
		uint8_t op = raw[pos++];
		uint32_t delta = 0;
		if (op == FLUX_OP_END)
		{
			break;
		}
		else if (op >= 1u && op <= 249u)
		{
			delta = (uint32_t)op;
		}
		else if (op == FLUX_OP_DELTA_U16)
		{
			delta = (uint32_t)read_le16(&raw[pos]);
			pos += 2u;
		}
		else if (op == FLUX_OP_DELTA_U32)
		{
			delta = read_le32(&raw[pos]);
			pos += 4u;
		}
		else if (op == FLUX_OP_INDEX)
		{
			pos += 4u;
			continue;
		}
		else
		{
			break;
		}

		if (delta == 0)
			continue;

		cur_tick += (uint64_t)delta;
		if (cur_tick >= limit_ticks)
			break;

		uint32_t pair_idx = (uint32_t)(cur_tick >> 4);
		uint32_t bit_off  = (uint32_t)(cur_tick & 15u);
		ddr3_words[pair_idx * 2u] |= (uint16_t)(0x8000u >> bit_off);
		emitted++;
	}

	*out_ddr3_bytes  = ddr3_bytes;
	*out_transitions = (emitted > 0) ? emitted : transitions;
	return 0;
}

/*
 * Executes a single-shot 50 MHz DDR3 DMA write sequence on Pauline's FPGA
 * with strict 600 ms WGATE safety timeout and guaranteed fpga_force_wgate_off()
 * on every exit path.
 *
 * Returns:
 *   UDP_STATUS_OK on success
 *   UDP_STATUS_ERR_TIMEOUT on 600 ms / index timeout
 *   UDP_STATUS_ERR_HW_FAIL on hardware error
 */
static uint8_t fpga_execute_ddr3_write(
	fpga_ctx *ctx,
	uint32_t write_bytes,
	int cue_at_index,
	int terminate_at_index,
	uint32_t *out_duration_us)
{
	uint64_t start_us;
	uint64_t elapsed_us = 0;
	uint32_t done_reg = 0;
	uint8_t status = UDP_STATUS_OK;
	int prev_index = 0;
	int saw_index_low = 0;

	*out_duration_us = 0;
	if (!ctx || !ctx->regs || !ctx->dump_buf)
		return UDP_STATUS_ERR_HW_FAIL;

	if (write_bytes < 512u)
		write_bytes = 512u;
	write_bytes = (write_bytes + 511u) & ~511u; /* Exact 128-word (512-byte) Avalon-MM burst alignment */
	if (write_bytes > DUMP_MAX_BUFFER_SIZE)
		write_bytes = DUMP_MAX_BUFFER_SIZE & ~511u;

	/* Memory barrier so DDR3 contents are visible to FPGA DMA master */
	__sync_synchronize();

	pthread_mutex_lock(&ctx->io_mutex);
	fpga_force_wgate_off_nosync(ctx);

	/* Configure single-shot DMA channel 4 at 50 MHz (while reset_drives(4)='1') */
	ctx->regs->dump_timeout_value       = 550u * 1000u; /* 550 ms FPGA index wait guard */
	ctx->regs->dump_delay_value         = 0u;
	ctx->regs->floppy_dump_base_address = (uint32_t)DUMP_IMAGE_BASE;
	ctx->regs->floppy_dump_buffer_size  = write_bytes;
	ctx->regs->floppy_continuous_mode  &= ~0x10u;

	/* 50 MHz clock (bit 22 = 0) & ensure Read/Dump bit 20 = 0 */
	ctx->regs->floppy_ctrl_control &= ~(CTRL_DUMP_START | CTRL_DUMP_25MHZ);

	/* Index cueing (bit 23: 0 = wait for index, 1 = immediate start) */
	if (cue_at_index)
		ctx->regs->floppy_ctrl_control &= ~CTRL_DUMP_IGNORE_INDEX;
	else
		ctx->regs->floppy_ctrl_control |= CTRL_DUMP_IGNORE_INDEX;

	prev_index = (ctx->regs->floppy_ctrl_control & CTRL_BIT_INDEX) ? 1 : 0;

	/* Two-key write arm BEFORE releasing dumper reset so DMA channel 4 enters DDR3-read mode immediately */
	ctx->regs->floppy_ctrl_control |= (CTRL_DUMP_ARM | CTRL_WRITE_ENABLE);
	usleep(10);

	/* Release reset_drives(4) and enable DMA channel 4 */
	ctx->regs->control_reg |= CONTROL_REG_DUMPER_EN;
	pthread_mutex_unlock(&ctx->io_mutex);

	start_us = monotonic_us();

	/* Poll completion with strict 600 ms WGATE safety ceiling */
	while (g_running)
	{
		done_reg = ctx->regs->floppy_done;
		if (done_reg & FLOPPY_DONE_IDX_TMO)
			break;
		if ((done_reg & FLOPPY_DONE_DUMP_OK) && (done_reg & FLOPPY_DONE_POP_EMPTY))
		{
			usleep(50); /* Allow final 32-bit shifter word to flush (hardware write_done cuts WGATE) */
			break;
		}

		if (terminate_at_index)
		{
			uint32_t cur_off = ctx->regs->floppy_dump_cur_track_offset;
			int idx_now = (ctx->regs->floppy_ctrl_control & CTRL_BIT_INDEX) ? 1 : 0;
			if (cur_off > 64u)
			{
				if (!idx_now)
					saw_index_low = 1;
				else if (saw_index_low && !prev_index)
					break; /* Second index rising edge: terminate write cleanly */
			}
			prev_index = idx_now;
		}

		elapsed_us = monotonic_us() - start_us;
		if (elapsed_us >= WRITE_FLUX_TIMEOUT_US)
		{
			status = UDP_STATUS_ERR_TIMEOUT;
			break;
		}

		usleep(250);
	}

	/* ALWAYS cut WGATE & DMA engine immediately on every exit path */
	fpga_force_wgate_off(ctx);

	elapsed_us = monotonic_us() - start_us;
	*out_duration_us = (uint32_t)elapsed_us;

	if (!g_running)
		return UDP_STATUS_ERR_HW_FAIL;
	if (status != UDP_STATUS_OK)
		return status;
	if (done_reg & FLOPPY_DONE_IDX_TMO)
		return UDP_STATUS_ERR_TIMEOUT;
	if ((done_reg & FLOPPY_DONE_DUMP_OK) || terminate_at_index)
		return UDP_STATUS_OK;

	return UDP_STATUS_ERR_TIMEOUT;
}

static void send_write_response(
	int sockfd,
	const struct sockaddr_in *peer,
	socklen_t peer_len,
	uint16_t seq,
	uint8_t status,
	uint32_t transitions_or_missing,
	uint32_t duration_us)
{
	uint8_t resp[UDP_WRITE_RESP_LEN];

	write_le32(&resp[0], UDP_BRIDGE_MAGIC);
	write_le16(&resp[4], seq);
	resp[6] = UDP_CMD_WRITE_FLUX;
	resp[7] = status;
	write_le32(&resp[8], transitions_or_missing);
	write_le32(&resp[12], duration_us);

	sendto(sockfd, resp, sizeof(resp), 0, (const struct sockaddr *)peer, peer_len);
}

/* -------------------------------------------------------------------------
 * UDP v1 Protocol Handler
 * ------------------------------------------------------------------------- */
static void release_hw_locked(fpga_ctx *ctx)
{
	if (!g_hw_locked)
		return;

	if (ctx)
	{
		fpga_force_wgate_off(ctx);
		if (g_motor_on)
		{
			fpga_set_motor(ctx, g_current_drive, 0);
			g_motor_on = 0;
		}
		if (g_drive_selected)
		{
			fpga_select_drive(ctx, g_current_drive, 0);
			g_drive_selected = 0;
		}
	}

	write_session_reset();
	g_hw_locked = 0;
	memset(&g_lock_owner, 0, sizeof(g_lock_owner));
	g_last_activity = 0;
}

static void check_lock_timeout_locked(fpga_ctx *ctx, time_t now)
{
	if (g_hw_locked && (now - g_last_activity) > UDP_LOCK_TIMEOUT_SEC)
	{
		printf("[pauline_udp] Hardware lock timed out after %ds of inactivity, releasing.\n",
		       UDP_LOCK_TIMEOUT_SEC);
		fflush(stdout);
		release_hw_locked(ctx);
	}
}

static void send_response(
	int sockfd,
	const struct sockaddr_in *peer,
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

static void handle_udp_packet(
	int sockfd,
	fpga_ctx *ctx,
	const uint8_t *buf,
	ssize_t len,
	const struct sockaddr_in *peer,
	socklen_t peer_len)
{
	uint32_t magic;
	uint16_t seq;
	uint8_t opcode;
	uint8_t status = UDP_STATUS_OK;
	uint8_t value  = 0;
	time_t now;

	if (len < UDP_HEADER_LEN)
		return;

	magic = read_le32(&buf[0]);
	if (magic != UDP_BRIDGE_MAGIC)
		return;

	seq    = read_le16(&buf[4]);
	opcode = buf[6];
	now    = time(NULL);

	pthread_mutex_lock(&g_lock_mutex);
	check_lock_timeout_locked(ctx, now);

	if (!ctx || !ctx->regs)
	{
		pthread_mutex_unlock(&g_lock_mutex);
		send_response(sockfd, peer, peer_len, seq, opcode, UDP_STATUS_ERR_HW_FAIL, 0);
		return;
	}

	switch (opcode)
	{
		case UDP_CMD_LOCK_HW:
		{
			if (g_hw_locked && !same_peer_ip(&g_lock_owner, peer))
			{
				status = UDP_STATUS_ERR_LOCKED;
				value  = 0;
			}
			else
			{
				g_hw_locked     = 1;
				g_lock_owner    = *peer;
				g_last_activity = now;
				status          = UDP_STATUS_OK;
				value           = UDP_BRIDGE_PROTO_VERSION;
				printf("[pauline_udp] LOCK_HW acquired by %s:%u\n",
				       inet_ntoa(peer->sin_addr), ntohs(peer->sin_port));
				fflush(stdout);
			}
			break;
		}

		case UDP_CMD_UNLOCK_HW:
		{
			if (!g_hw_locked)
			{
				status = UDP_STATUS_OK;
				value  = 0;
			}
			else if (!same_peer_ip(&g_lock_owner, peer))
			{
				status = UDP_STATUS_ERR_LOCKED;
				value  = 0;
			}
			else
			{
				printf("[pauline_udp] UNLOCK_HW by %s:%u\n",
				       inet_ntoa(peer->sin_addr), ntohs(peer->sin_port));
				fflush(stdout);
				release_hw_locked(ctx);
				status = UDP_STATUS_OK;
				value  = 0;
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
			int side  = buf[8] ? 1 : 0;
			int new_bus_mode = (len >= UDP_HEADER_LEN + 3) ? (buf[9] ? BUS_MODE_IBM_PC : BUS_MODE_SHUGART) : ctx->bus_mode;

			if (drive < 0 || drive >= MAX_DRIVES)
			{
				status = UDP_STATUS_ERR_BAD_PARAM;
				break;
			}

			/* Optional step_delay_us (u16 LE at offset 10..12, backward-compatible) */
			if (len >= UDP_HEADER_LEN + 5)
			{
				uint16_t req_step_us = read_le16(&buf[10]);
				if (req_step_us > 0u)
				{
					if (req_step_us < 500u)
						req_step_us = 500u;
					if (req_step_us > 30000u)
						req_step_us = 30000u;
					if ((unsigned int)req_step_us != ctx->step_rate_us)
					{
						unsigned int old_step = ctx->step_rate_us;
						ctx->step_rate_us = (unsigned int)req_step_us;
						pthread_mutex_lock(&ctx->io_mutex);
						ctx->regs->floppy_ctrl_steprate = ctx->step_rate_us;
						pthread_mutex_unlock(&ctx->io_mutex);
						printf("[pauline_udp] Step delay updated: %u us -> %u us\n",
						       old_step, ctx->step_rate_us);
						fflush(stdout);
					}
				}
			}

			int bus_changed  = (new_bus_mode != ctx->bus_mode);
			int side_changed = (side != g_current_side);
			int was_motor_on = g_motor_on;

			if (bus_changed)
			{
				/* De-assert all drive/motor lines under the previous wiring mask before switching */
				if (g_motor_on)
				{
					fpga_set_motor(ctx, g_current_drive, 0);
					g_motor_on = 0;
				}
				if (g_drive_selected)
				{
					fpga_select_drive(ctx, g_current_drive, 0);
					g_drive_selected = 0;
				}
				fpga_apply_bus_mode(ctx, new_bus_mode);
				printf("[pauline_udp] Bus mode switched hot -> %s\n",
				       (ctx->bus_mode == BUS_MODE_IBM_PC) ? "IBM PC" : "Shugart");
				fflush(stdout);
			}
			else if (g_drive_selected && g_current_drive != drive)
			{
				if (g_motor_on)
				{
					fpga_set_motor(ctx, g_current_drive, 0);
					g_motor_on = 0;
				}
				fpga_select_drive(ctx, g_current_drive, 0);
			}

			g_current_drive  = drive;
			g_current_side   = side;
			fpga_select_drive(ctx, g_current_drive, 1);
			fpga_set_side(ctx, g_current_side);
			g_drive_selected = 1;

			if (side_changed)
				delay_us(HEAD_SWITCH_SETTLE_US);

			if (bus_changed && was_motor_on)
			{
				fpga_set_motor(ctx, g_current_drive, 1);
				g_motor_on = 1;
			}

			g_last_activity  = now;
			status           = UDP_STATUS_OK;
			value            = (uint8_t)ctx->bus_mode;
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
			fpga_set_motor(ctx, g_current_drive, on);
			g_motor_on      = on;
			g_last_activity = now;
			status          = UDP_STATUS_OK;
			value           = (uint8_t)on;
			break;
		}

		case UDP_CMD_RECALIBRATE:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				status = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				break;
			}

			int ret   = fpga_recalibrate(ctx, g_current_drive);
			int trk00 = fpga_read_trk00(ctx);
			g_last_activity = now;

			status = (ret < 0) ? UDP_STATUS_ERR_HW_FAIL : UDP_STATUS_OK;
			value  = trk00 ? 1 : 0;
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
			int max_steps    = ctx->drive_max_steps[g_current_drive];
			if (max_steps <= 0)
				max_steps = DEFAULT_MAX_TRACK;
			if (target_track > max_steps)
				target_track = max_steps;

			int cur_track = ctx->drive_cur_track[g_current_drive];
			if (cur_track < 0)
				cur_track = 0;

			if (target_track == 0)
			{
				if (!fpga_read_trk00(ctx))
					fpga_recalibrate(ctx, g_current_drive);
				else
					ctx->drive_cur_track[g_current_drive] = 0;
			}
			else if (target_track > cur_track)
			{
				fpga_move_head(ctx, 1, target_track - cur_track, g_current_drive);
				delay_us(HEAD_SETTLE_US);
			}
			else if (target_track < cur_track)
			{
				fpga_move_head(ctx, 0, cur_track - target_track, g_current_drive);
				delay_us(HEAD_SETTLE_US);
			}

			int trk00 = fpga_read_trk00(ctx);
			g_last_activity = now;
			status          = UDP_STATUS_OK;
			value           = trk00 ? 1 : 0;
			break;
		}

		case UDP_CMD_READ_TRK00:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				status = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				break;
			}

			int trk00 = fpga_read_trk00(ctx);
			g_last_activity = now;
			status          = UDP_STATUS_OK;
			value           = trk00 ? 1 : 0;
			break;
		}

		case UDP_CMD_GET_STATUS:
		{
			uint8_t bits = 0;
			if (fpga_read_trk00(ctx)) bits |= (1u << 0);
			if (fpga_read_index(ctx)) bits |= (1u << 1);
			if (fpga_read_wpt(ctx))   bits |= (1u << 2);
			if (g_motor_on)           bits |= (1u << 3);
			if (g_current_side)       bits |= (1u << 4);
			if (g_hw_locked)          bits |= (1u << 5);
			status = UDP_STATUS_OK;
			value  = bits;
			break;
		}

		case UDP_CMD_PANIC_RESET:
		{
			fpga_force_wgate_off(ctx);
			write_session_reset();
			if (g_motor_on)
			{
				fpga_set_motor(ctx, g_current_drive, 0);
				g_motor_on = 0;
			}
			fpga_set_side(ctx, 0);
			g_current_side = 0;
			if (g_hw_locked && same_peer_ip(&g_lock_owner, peer))
				g_last_activity = now;
			status = UDP_STATUS_OK;
			value  = 0;
			break;
		}

		case UDP_CMD_WRITE_FLUX_CHUNK:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				status = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				break;
			}
			if (len < (ssize_t)(UDP_HEADER_LEN + UDP_WRITE_CHUNK_HDR_LEN))
			{
				status = UDP_STATUS_ERR_BAD_PARAM;
				break;
			}

			uint16_t session_id   = read_le16(&buf[7]);
			uint16_t chunk_seq    = read_le16(&buf[9]);
			uint16_t total_chunks = read_le16(&buf[11]);
			uint32_t offset       = read_le32(&buf[13]);
			uint16_t chunk_len    = read_le16(&buf[17]);
			uint32_t expected_crc = read_le32(&buf[19]);
			const uint8_t *payload = &buf[UDP_HEADER_LEN + UDP_WRITE_CHUNK_HDR_LEN];

			if (total_chunks == 0 || total_chunks > WRITE_FLUX_MAX_CHUNKS || chunk_seq >= total_chunks)
			{
				status = UDP_STATUS_ERR_BAD_PARAM;
				break;
			}
			if ((ssize_t)(UDP_HEADER_LEN + UDP_WRITE_CHUNK_HDR_LEN + chunk_len) > len)
			{
				status = UDP_STATUS_ERR_BAD_PARAM;
				break;
			}
			if ((uint64_t)offset + (uint64_t)chunk_len > (uint64_t)WRITE_FLUX_MAX_COMP_SIZE)
			{
				status = UDP_STATUS_ERR_BAD_PARAM;
				break;
			}

			uint32_t actual_crc = crc32_ieee(payload, (size_t)chunk_len);
			if (actual_crc != expected_crc)
			{
				status = UDP_STATUS_ERR_CRC;
				break;
			}

			if (!g_write_session.active ||
			    g_write_session.session_id != session_id ||
			    g_write_session.total_chunks != total_chunks)
			{
				write_session_reset();
				g_write_session.active       = 1;
				g_write_session.session_id   = session_id;
				g_write_session.total_chunks = total_chunks;
			}

			if (chunk_len > 0)
				memcpy(&g_write_session.comp_buf[offset], payload, (size_t)chunk_len);

			uint32_t end_off = offset + (uint32_t)chunk_len;
			if (end_off > g_write_session.comp_len)
				g_write_session.comp_len = end_off;

			write_bitmap_set(chunk_seq);
			g_last_activity = now;
			status = UDP_STATUS_OK;
			value  = 0;
			break;
		}

		case UDP_CMD_WRITE_FLUX:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				uint8_t st = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				pthread_mutex_unlock(&g_lock_mutex);
				send_write_response(sockfd, peer, peer_len, seq, st, 0, 0);
				return;
			}
			if (len < (ssize_t)(UDP_HEADER_LEN + UDP_WRITE_FLUX_PARAM_LEN))
			{
				fpga_force_wgate_off(ctx);
				pthread_mutex_unlock(&g_lock_mutex);
				send_write_response(sockfd, peer, peer_len, seq, UDP_STATUS_ERR_BAD_PARAM, 0, 0);
				return;
			}

			uint16_t session_id         = read_le16(&buf[7]);
			uint32_t uncompressed_len   = read_le32(&buf[9]);
			int      cue_at_index       = buf[13] ? 1 : 0;
			int      terminate_at_index = buf[14] ? 1 : 0;
			uint8_t  flags              = buf[15];

			/* 1. Hardware WPROT check BEFORE touching WGATE */
			if (fpga_read_wpt(ctx))
			{
				fpga_force_wgate_off(ctx);
				g_last_activity = now;
				pthread_mutex_unlock(&g_lock_mutex);
				send_write_response(sockfd, peer, peer_len, seq, UDP_STATUS_ERR_WPROT, 0, 0);
				return;
			}

			uint32_t write_bytes = 0;
			uint32_t transitions_written = 0;
			uint32_t duration_us = 0;

			if (flags & WRITE_FLAG_DC_ERASE)
			{
				/* DC Erase mode: uncompressed_len = erase duration in 50 MHz ticks */
				uint32_t erase_ticks = uncompressed_len;
				if (erase_ticks == 0)
					erase_ticks = 11000000u; /* 220 ms default @ 50 MHz */
				uint64_t bytes64 = (((uint64_t)erase_ticks + 15ULL) / 16ULL * 4ULL + 511ULL) & ~511ULL;
				if (bytes64 < DUMP_MIN_BUFFER_SIZE)
					bytes64 = DUMP_MIN_BUFFER_SIZE;
				if (bytes64 > DUMP_MAX_BUFFER_SIZE)
					bytes64 = DUMP_MAX_BUFFER_SIZE & ~511ULL;
				write_bytes = (uint32_t)bytes64;
				memset(ctx->dump_buf, 0, write_bytes);
				transitions_written = 0;
			}
			else
			{
				/* 2. Verify all chunks 0..total_chunks-1 are present */
				if (!g_write_session.active ||
				    g_write_session.session_id != session_id ||
				    g_write_session.total_chunks == 0)
				{
					fpga_force_wgate_off(ctx);
					pthread_mutex_unlock(&g_lock_mutex);
					send_write_response(sockfd, peer, peer_len, seq, UDP_STATUS_ERR_MISSING_CHUNK, 0, 0);
					return;
				}

				uint16_t ci;
				for (ci = 0; ci < g_write_session.total_chunks; ci++)
				{
					if (!write_bitmap_test(ci))
					{
						fpga_force_wgate_off(ctx);
						pthread_mutex_unlock(&g_lock_mutex);
						send_write_response(sockfd, peer, peer_len, seq,
						                    UDP_STATUS_ERR_MISSING_CHUNK, (uint32_t)ci, 0);
						return;
					}
				}

				if (uncompressed_len == 0 || uncompressed_len > WRITE_FLUX_MAX_RAW_SIZE)
				{
					fpga_force_wgate_off(ctx);
					pthread_mutex_unlock(&g_lock_mutex);
					send_write_response(sockfd, peer, peer_len, seq, UDP_STATUS_ERR_BAD_PARAM, 0, 0);
					return;
				}

				/* 3. LZ4 decompression */
				uint8_t *raw_buf = (uint8_t *)malloc(uncompressed_len);
				if (!raw_buf)
				{
					fpga_force_wgate_off(ctx);
					pthread_mutex_unlock(&g_lock_mutex);
					send_write_response(sockfd, peer, peer_len, seq, UDP_STATUS_ERR_HW_FAIL, 0, 0);
					return;
				}

				int dec_len = LZ4_decompress_safe(
					(const char *)g_write_session.comp_buf,
					(char *)raw_buf,
					(int)g_write_session.comp_len,
					(int)uncompressed_len);
				if (dec_len < 0)
				{
					free(raw_buf);
					fpga_force_wgate_off(ctx);
					pthread_mutex_unlock(&g_lock_mutex);
					send_write_response(sockfd, peer, peer_len, seq, UDP_STATUS_ERR_LZ4, 0, 0);
					return;
				}

				/* 4. Convert 50 MHz flux intervals to DDR3 16-tick bitmap words */
				int ddr3_rc = decode_flux_stream_to_ddr3(
					raw_buf,
					(uint32_t)dec_len,
					ctx->dump_buf,
					(uint32_t)DUMP_MAX_BUFFER_SIZE,
					&write_bytes,
					&transitions_written);
				free(raw_buf);

				if (ddr3_rc != 0)
				{
					fpga_force_wgate_off(ctx);
					pthread_mutex_unlock(&g_lock_mutex);
					send_write_response(sockfd, peer, peer_len, seq, UDP_STATUS_ERR_BAD_PARAM, 0, 0);
					return;
				}
			}

			/* 5. Execute FPGA write sequence (fpga_force_wgate_off called unconditionally inside) */
			uint8_t wr_st = fpga_execute_ddr3_write(
				ctx,
				write_bytes,
				cue_at_index,
				terminate_at_index,
				&duration_us);

			/* Extra safety guarantee on exit */
			fpga_force_wgate_off(ctx);
			g_last_activity = time(NULL);
			pthread_mutex_unlock(&g_lock_mutex);
			send_write_response(sockfd, peer, peer_len, seq, wr_st, transitions_written, duration_us);
			return;
		}

		case UDP_CMD_READ_FLUX:
		{
			if (!g_hw_locked || !same_peer_ip(&g_lock_owner, peer))
			{
				status = g_hw_locked ? UDP_STATUS_ERR_LOCKED : UDP_STATUS_ERR_NOT_LOCKED;
				break;
			}

			uint8_t revs = (len >= UDP_HEADER_LEN + 1) ? buf[7] : 2u;
			uint16_t duration_ms = (len >= UDP_HEADER_LEN + 3) ? read_le16(&buf[8]) : 0u;
			uint32_t eff_ms;

			if (duration_ms > 0)
			{
				eff_ms = (uint32_t)duration_ms;
			}
			else
			{
				if (revs == 0)
					revs = 2u;
				if (revs > 5u)
					revs = 5u;
				/* ~215 ms per revolution @ 300 RPM + 30 ms margin so N+1 index pulses fit */
				eff_ms = (uint32_t)revs * 215u + 30u;
			}

			if (eff_ms < 50u)
				eff_ms = 50u;
			if (eff_ms > 1300u)
				eff_ms = 1300u;

			uint32_t capture_bytes = eff_ms * DUMP_BYTES_PER_MS;
			uint32_t captured_bytes = 0;
			int cap_rc = fpga_capture_flux_ddr3(ctx, capture_bytes, 0, &captured_bytes);
			g_last_activity = time(NULL);

			if (cap_rc < 0)
			{
				status = UDP_STATUS_ERR_HW_FAIL;
				value  = 0;
				break;
			}

			uint8_t *raw_stream = NULL;
			uint32_t raw_len = 0;

			if (cap_rc == 1 || captured_bytes == 0)
			{
				/* Index timeout (no disk / no index pulse): send empty stream [FLUX_OP_END] */
				uint8_t empty_stream[1] = { FLUX_OP_END };
				int send_rc = send_lz4_flux_chunks(sockfd, peer, peer_len, seq, empty_stream, 1u);
				pthread_mutex_unlock(&g_lock_mutex);
				if (send_rc != 0)
					send_response(sockfd, peer, peer_len, seq, opcode, UDP_STATUS_ERR_HW_FAIL, 0);
				return;
			}

			if (encode_ddr3_flux_stream(ctx->dump_buf, captured_bytes, &raw_stream, &raw_len) != 0)
			{
				status = UDP_STATUS_ERR_HW_FAIL;
				value  = 0;
				break;
			}

			int send_rc = send_lz4_flux_chunks(sockfd, peer, peer_len, seq, raw_stream, raw_len);
			free(raw_stream);
			pthread_mutex_unlock(&g_lock_mutex);

			if (send_rc != 0)
				send_response(sockfd, peer, peer_len, seq, opcode, UDP_STATUS_ERR_HW_FAIL, 0);
			return;
		}

		default:
			status = UDP_STATUS_ERR_BAD_CMD;
			value  = 0;
			break;
	}

	pthread_mutex_unlock(&g_lock_mutex);
	send_response(sockfd, peer, peer_len, seq, opcode, status, value);
}

/* -------------------------------------------------------------------------
 * Entry Point
 * ------------------------------------------------------------------------- */
static void print_usage(const char *prog)
{
	printf("Usage: %s [-p PORT] [-s STEP_RATE_US] [--pc | --shugart]\n", prog);
	printf("  -p PORT          UDP listen port (default: %d)\n", UDP_BRIDGE_DEFAULT_PORT);
	printf("  -s STEP_RATE_US  Step rate in microseconds (default: %u)\n", DEFAULT_STEP_RATE_US);
	printf("  --pc             Use IBM PC drive A:/B: select/motor pinout (default)\n");
	printf("  --shugart        Use Shugart DS0..DS3 + common MOTON pinout\n");
}

int main(int argc, char **argv)
{
	int port = UDP_BRIDGE_DEFAULT_PORT;
	unsigned int step_rate_us = DEFAULT_STEP_RATE_US;
	int bus_mode = BUS_MODE_IBM_PC; /* Default: IBM PC (1) */
	int i;

	for (i = 1; i < argc; i++)
	{
		if ((strcmp(argv[i], "-p") == 0) && (i + 1 < argc))
		{
			port = atoi(argv[++i]);
		}
		else if ((strcmp(argv[i], "-s") == 0) && (i + 1 < argc))
		{
			step_rate_us = (unsigned int)strtoul(argv[++i], NULL, 10);
		}
		else if (strcmp(argv[i], "--pc") == 0)
		{
			bus_mode = BUS_MODE_IBM_PC;
		}
		else if (strcmp(argv[i], "--shugart") == 0)
		{
			bus_mode = BUS_MODE_SHUGART;
		}
		else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
		{
			print_usage(argv[0]);
			return 0;
		}
		else
		{
			fprintf(stderr, "Unknown argument: %s\n", argv[i]);
			print_usage(argv[0]);
			return 1;
		}
	}

	if (port <= 0 || port > 65535)
	{
		fprintf(stderr, "Invalid UDP port: %d\n", port);
		return 1;
	}

	crc32_init_table();

	/* Install SIGINT & SIGTERM handlers (no SA_RESTART so recvfrom wakes immediately) */
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = signal_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	fpga_ctx fpga;
	if (fpga_init(&fpga, bus_mode, step_rate_us) != 0)
		return 1;
	g_sig_fpga_ctx = &fpga;
	write_session_reset();

	int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
	if (sockfd < 0)
	{
		perror("[pauline_udp] socket() failed");
		g_sig_fpga_ctx = NULL;
		fpga_deinit(&fpga);
		return 1;
	}

	int optval = 1;
	setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval));

	/* Increase UDP send & receive buffers for smooth LZ4 burst streaming */
	int sockbuf = 512 * 1024;
	setsockopt(sockfd, SOL_SOCKET, SO_SNDBUF, &sockbuf, sizeof(sockbuf));
	setsockopt(sockfd, SOL_SOCKET, SO_RCVBUF, &sockbuf, sizeof(sockbuf));

	/* Periodic wake-up so stale locks expire even without incoming traffic */
	struct timeval tv;
	tv.tv_sec  = 2;
	tv.tv_usec = 0;
	setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	struct sockaddr_in server_addr;
	memset(&server_addr, 0, sizeof(server_addr));
	server_addr.sin_family      = AF_INET;
	server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
	server_addr.sin_port        = htons((uint16_t)port);

	if (bind(sockfd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0)
	{
		perror("[pauline_udp] bind() failed");
		close(sockfd);
		fpga_deinit(&fpga);
		return 1;
	}

	printf("[pauline_udp] Standalone UDP bridge v%d listening on 0.0.0.0:%d (%s mode, step=%uus, LZ4 flux 50MHz)\n",
	       UDP_BRIDGE_PROTO_VERSION,
	       port,
	       (bus_mode == BUS_MODE_IBM_PC) ? "IBM PC" : "Shugart",
	       step_rate_us);
	fflush(stdout);

	while (g_running)
	{
		uint8_t buf[UDP_RX_BUF_SIZE];
		struct sockaddr_in peer;
		socklen_t peer_len = sizeof(peer);
		ssize_t n = recvfrom(sockfd, buf, sizeof(buf), 0,
		                     (struct sockaddr *)&peer, &peer_len);

		if (n < 0)
		{
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			{
				pthread_mutex_lock(&g_lock_mutex);
				check_lock_timeout_locked(&fpga, time(NULL));
				pthread_mutex_unlock(&g_lock_mutex);
				continue;
			}
			continue;
		}

		handle_udp_packet(sockfd, &fpga, buf, n, &peer, peer_len);
	}

	printf("\n[pauline_udp] Signal received, shutting down cleanly...\n");
	fflush(stdout);

	pthread_mutex_lock(&g_lock_mutex);
	fpga_force_wgate_off(&fpga);
	release_hw_locked(&fpga);
	pthread_mutex_unlock(&g_lock_mutex);

	close(sockfd);
	g_sig_fpga_ctx = NULL;
	fpga_deinit(&fpga);

	printf("[pauline_udp] Motor off, /dev/mem unmapped. Bye.\n");
	return 0;
}
