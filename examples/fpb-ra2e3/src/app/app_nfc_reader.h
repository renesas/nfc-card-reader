/***********************************************************************************************************************
 * Copyright (c) 2026 Renesas Electronics Corporation and/or its affiliates
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Project     : PTX1K
 * Module      : IOT_READER Demo
 * File        : app_nfc_reader.h
 *
 * Description :
 **********************************************************************************************************************/

#ifndef APP_NFC_READER_H_
#define APP_NFC_READER_H_

#include "hal_data.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ####################################################################################################################
 * DEFINES
 * ####################################################################################################################
 */

/* Enable on-board LED feedback (comment out to disable LED code entirely). */
#define APP_NFC_READER_LED_EN

/* Print a "Read status" line when a card read did not complete (no NDEF,
 * too large, read failed ...). Off by default: when a card is lifted off the
 * reader the last read often ends with "read failed", which is confusing as
 * the last line a user sees. Set to 1 for diagnostics. */
#ifndef APP_NFC_READER_SHOW_READ_STATUS
#define APP_NFC_READER_SHOW_READ_STATUS   0
#endif

#define APP_NFC_READER_SEPARATOR_TOP "=========== DATA EXCHANGE ================\r\n"
#define APP_NFC_READER_SEPARATOR_BOT "==========================================\r\n"

#if defined(APP_NFC_READER_LED_EN)
#define APP_NFC_READER_LED_1         LED1
#define APP_NFC_READER_LED_2         LED2_PMOD1_GPIO9

#endif /* APP_NFC_READER_LED_EN */

/**
 * \brief IoT Reader application.
 *
 * This function is the entry point for the IoT Reader application with discovery loop.
 *
 */
void app_nfc_reader_entry(void);

#ifdef __cplusplus
}
#endif

#endif /* Guard */
