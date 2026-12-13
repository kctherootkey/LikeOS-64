// LikeOS - device-mapper: what the rest of the kernel calls
//
// dm_init() sets the device-mapper up at boot, once the shared work queues
// exist: its own I/O work queue, block major 253, /dev/mapper and the
// control node /dev/mapper/control (misc 10:236).
//
// Copyright (C) 2026 The LikeOS Project

#ifndef LIKEOS_DEV_MD_DM_H
#define LIKEOS_DEV_MD_DM_H

int dm_init(void);

#endif /* LIKEOS_DEV_MD_DM_H */
