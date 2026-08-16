// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Jeff Flitton <jeff@flitton.dev>
 *   Original linux-7.0 driver.
 * Copyright (C) 2026 Andrei Kazialetski <andrei.kazialetski@gmail.com>
 *   USB-bridge (chunked) support, diagnostic build variant, and improvements.
 *
 * DaynaPORT and Dayna are trademarks of Dayna Communications, Inc.
 */
#define SCSILINK_MODULE_NAME "scsilink_diag"
#define SCSILINK_MODULE_DESCRIPTION "DaynaPORT SCSI/Link diagnostic Ethernet driver"
#define SCSILINK_DIAG 1
#define SCSILINK_NO_ALIAS 1

#include "scsilink.c"
