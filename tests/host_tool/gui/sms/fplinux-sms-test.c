/* SPDX-License-Identifier: GPL-2.0-only */
#include "fplinux-sms.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
	static const char *const pdus[] = {
		"000005912143F50000622172600000000BC8329BFD06DDDF723619",
		"000005912143F50008622172600000000C041F04400438043204350442",
		"000005912143F500106221726000000008D4F29C0E8AC966",
		"000005912143F50004622172600000000443616665",
	};
	static const char *const texts[] = { "Hello world", "Привет",
					     "Test 123", "Cafe" };
	char response[8192], encoded[8192];
	struct fplinux_sms_message message;
	struct fplinux_sms_inbox inbox, parsed;
	size_t used = 0, length;

	for (size_t i = 0; i < sizeof(pdus) / sizeof(pdus[0]); ++i) {
		assert(fplinux_sms_decode_pdu(pdus[i], (unsigned int)i + 1, 0,
					      &message));
		assert(!strcmp(message.address, "+12345"));
		assert(!strcmp(message.timestamp, "2026-12-27 06:00:00"));
		assert(!strcmp(message.text, texts[i]));
		used += (size_t)snprintf(response + used,
					 sizeof(response) - used,
					 "+CMGL: %zu,0,,%zu\r\n%s\r\n",
					 i + 1, strlen(pdus[i]) / 2, pdus[i]);
	}
	used += (size_t)snprintf(response + used, sizeof(response) - used,
				 "OK\r\n");
	assert(fplinux_sms_parse_cmgl(response, used, &inbox));
	assert(inbox.count == 4);
	assert(!strcmp(inbox.messages[0].text, texts[0]));
	assert(!strcmp(inbox.messages[1].text, texts[1]));
	length = fplinux_sms_inbox_encode(&inbox, encoded, sizeof(encoded));
	assert(length);
	assert(fplinux_sms_inbox_parse(encoded, length, &parsed));
	assert(parsed.count == 4);
	assert(!strcmp(parsed.messages[1].text, texts[1]));
	assert(!fplinux_sms_parse_cmgl("+CMS ERROR: 321\r\n", 18,
				       &parsed));
	puts("PASS: SMS PDU decoding and inbox round-trip");
	return 0;
}
