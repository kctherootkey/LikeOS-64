/*
 * <linux/can.h> -- Controller Area Network sockets.
 *
 * AF_CAN is not implemented here: socket(2) refuses it with EAFNOSUPPORT.
 * The protocol numbers are defined for software that uses CAN where it
 * exists.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LINUX_CAN_H
#define _LINUX_CAN_H

#define CAN_RAW    1
#define CAN_BCM    2
#define CAN_TP16   3
#define CAN_TP20   4
#define CAN_MCNET  5
#define CAN_ISOTP  6
#define CAN_J1939  7
#define CAN_NPROTO 8

#endif /* _LINUX_CAN_H */
