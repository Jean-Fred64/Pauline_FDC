/*
//
// Pauline UDP Binary Bridge for AlignTesterDiag
//
// Isolates the UDP mechanical control bridge and hardware exclusivity lock
// cleanly from the existing HFE archiving and WebSocket logic.
//
*/

#ifndef _UDP_BRIDGE_H_
#define _UDP_BRIDGE_H_

#include <stdint.h>

#define UDP_BRIDGE_DEFAULT_PORT   9000
#define UDP_BRIDGE_MAGIC          0x504C4E01u /* "PLN\x01" Little-Endian */
#define UDP_BRIDGE_PROTO_VERSION  0x01

/* Binary UDP opcodes */
#define UDP_CMD_LOCK_HW           0x01
#define UDP_CMD_UNLOCK_HW         0x02
#define UDP_CMD_SELECT_DRIVE      0x10
#define UDP_CMD_MOTOR             0x11
#define UDP_CMD_RECALIBRATE       0x12
#define UDP_CMD_SEEK              0x13
#define UDP_CMD_READ_TRK00        0x14

/* Response status codes */
#define UDP_STATUS_OK             0x00
#define UDP_STATUS_ERR_BAD_CMD    0x01
#define UDP_STATUS_ERR_LOCKED     0x02
#define UDP_STATUS_ERR_NOT_LOCKED 0x03
#define UDP_STATUS_ERR_HW_FAIL    0x04
#define UDP_STATUS_ERR_BAD_PARAM  0x05

/* Starts the detached UDP bridge listener thread on port 9000.
 * Returns 0 on success, -1 on failure. */
int udp_bridge_start(void * fpga);

/* Returns 1 if an AlignTesterDiag UDP session currently holds the hardware lock, 0 otherwise. */
int udp_bridge_is_hw_locked(void);

#endif /* _UDP_BRIDGE_H_ */
