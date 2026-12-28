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

	/* Multipart SMS: two GSM-7 segments with an 8-bit concat reference. */
	static const char *const part1 =
		"004005912143F50000622172600000000D0500032A0201906536FB0D02";
	static const char *const part2 =
		"004005912143F50000622172600080000C0500032A0202EE6F399B0C";
	static const char *const part_other =
		"004005912143F50000622172600000000E06080412340201D0B09C0E0A02";
	assert(fplinux_sms_decode_pdu(part1, 91, 0, &message));
	assert(message.concatenated);
	assert(message.concat_ref == 42 && message.concat_parts == 2 &&
	       message.concat_part == 1);
	assert(!strcmp(message.text, "Hello "));
	assert(fplinux_sms_decode_pdu(part2, 92, 1, &message));
	assert(message.concatenated && message.concat_part == 2);
	assert(!strcmp(message.text, "world"));
	used = (size_t)snprintf(
		response, sizeof(response),
		"+CMGL: 91,0,,29\r\n%s\r\n"
		"+CMGL: 92,1,,28\r\n%s\r\n"
		"+CMGL: 93,0,,30\r\n%s\r\nOK\r\n",
		part1, part2, part_other);
	assert(fplinux_sms_parse_cmgl(response, used, &inbox));
	assert(inbox.count == 2);
	assert(!strcmp(inbox.messages[0].text, "Hello world"));
	assert(inbox.messages[0].concatenated &&
	       inbox.messages[0].concat_parts == 2 &&
	       inbox.messages[0].concat_part == 0);
	assert(inbox.messages[0].status == 0 && inbox.messages[0].index == 91);
	assert(!strcmp(inbox.messages[0].timestamp,
		       "2026-12-27 06:00:00"));
	assert(!strcmp(inbox.messages[1].text, "Part A"));
	assert(inbox.messages[1].concatenated &&
	       inbox.messages[1].concat_ref == 0x1234 &&
	       inbox.messages[1].concat_part == 1);

	/* Complete 16-bit-reference group (the MegaFon/CP long-SMS form). */
	static const char *const part_b1 =
		"004005912143F50000622172600000000E06080412340201D0B09C0E0A02";
	static const char *const part_b2 =
		"004005912143F500006221726000000010060804123402022B10342CA78384";
	used = (size_t)snprintf(
		response, sizeof(response),
		"+CMGL: 94,0,,30\r\n%s\r\n"
		"+CMGL: 95,1,,31\r\n%s\r\nOK\r\n",
		part_b1, part_b2);
	assert(fplinux_sms_parse_cmgl(response, used, &inbox));
	assert(inbox.count == 1);
	assert(!strcmp(inbox.messages[0].text, "Part A+ Part B"));
	assert(inbox.messages[0].concat_ref == 0x1234);

	/* An incomplete group must stay as separate parts, never invented. */
	used = (size_t)snprintf(
		response, sizeof(response),
		"+CMGL: 91,0,,29\r\n%s\r\n"
		"+CMGL: 92,1,,28\r\n%s\r\nOK\r\n",
		part1, part2);
	assert(fplinux_sms_parse_cmgl(response, used, &inbox));
	assert(inbox.count == 1 && !strcmp(inbox.messages[0].text,
					   "Hello world"));
	used = (size_t)snprintf(
		response, sizeof(response),
		"+CMGL: 91,0,,29\r\n%s\r\nOK\r\n", part1);
	assert(fplinux_sms_parse_cmgl(response, used, &inbox));
	assert(inbox.count == 1 && !strcmp(inbox.messages[0].text, "Hello "));
	puts("PASS: SMS PDU decoding and inbox round-trip");
	return 0;
}
