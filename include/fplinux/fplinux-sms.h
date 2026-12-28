/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef FPLINUX_SMS_H
#define FPLINUX_SMS_H

#include <stdbool.h>
#include <stddef.h>

#define FPLINUX_SMS_INBOX_PATH "/run/fplinux-sms/inbox"
#define FPLINUX_SMS_MAX_MESSAGES 128U
#define FPLINUX_SMS_ADDRESS_BYTES 64U
#define FPLINUX_SMS_TIMESTAMP_BYTES 32U
#define FPLINUX_SMS_TEXT_BYTES 512U

struct fplinux_sms_message {
	unsigned int index;
	int status;
	char address[FPLINUX_SMS_ADDRESS_BYTES];
	char timestamp[FPLINUX_SMS_TIMESTAMP_BYTES];
	char text[FPLINUX_SMS_TEXT_BYTES];
};

struct fplinux_sms_inbox {
	size_t count;
	struct fplinux_sms_message messages[FPLINUX_SMS_MAX_MESSAGES];
};

/*
 * Decode a PDU-mode +CMGL response (AT+CMGL=4) into messages. The response
 * may be empty (OK only) or contain failed/malformed entries, which are
 * skipped rather than invented. Returns false only for a non-OK response.
 */
bool fplinux_sms_parse_cmgl(const char *response, size_t length,
			    struct fplinux_sms_inbox *inbox);

/* Decode one SMS-DELIVER PDU hex string into message. */
bool fplinux_sms_decode_pdu(const char *pdu, unsigned int index, int status,
			    struct fplinux_sms_message *message);

/* Serialize and parse the shared inbox file consumed by the Messages app. */
size_t fplinux_sms_inbox_encode(const struct fplinux_sms_inbox *inbox,
				char *buffer, size_t size);
bool fplinux_sms_inbox_parse(const char *data, size_t size,
			     struct fplinux_sms_inbox *inbox);

#endif
