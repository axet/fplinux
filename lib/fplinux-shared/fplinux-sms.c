/* SPDX-License-Identifier: GPL-2.0-only */
#define _POSIX_C_SOURCE 200809L
#include "fplinux-sms.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define SMS_RECORD_FILE_MAX 65536U
#define SMS_SERVICE_FILE_MAX 524288U

static const char *const gsm7_default[128] = {
	"@",  "\xc2\xa3", "$",  "\xc2\xa5", "\xc3\xa8", "\xc3\xa9",
	"\xc3\xb9", "\xc3\xac", "\xc3\xb2", "\xc3\x87", "\n", "\xc3\x98",
	"\xc3\xb8", "\r", "\xc3\x85", "\xc3\xa5", "\xce\x94", "_",
	"\xce\xa6", "\xce\x93", "\xce\x9b", "\xce\xa9", "\xce\xa0",
	"\xce\xa8", "\xce\xa3", "\xce\x98", "\xce\x9e", "\x1b",
	"\xc3\x86", "\xc3\xa6", "\xc3\x9f", "\xc3\x89", " ",  "!",
	"\"",  "#",  "\xc2\xa4", "%",  "&",  "'",  "(",  ")",  "*",
	"+",   ",",  "-",  ".",  "/",  "0",  "1",  "2",  "3",  "4",
	"5",   "6",  "7",  "8",  "9",  ":",  ";",  "<",  "=",  ">",
	"?",   "\xc2\xa1", "A", "B", "C", "D", "E", "F", "G", "H",
	"I",   "J",  "K",  "L",  "M",  "N",  "O",  "P",  "Q",  "R",
	"S",   "T",  "U",  "V",  "W",  "X",  "Y",  "Z",  "\xc3\x84",
	"\xc3\x96", "\xc3\x91", "\xc3\x9c", "\xc2\xa7", "\xc2\xbf",
	"a",   "b",  "c",  "d",  "e",  "f",  "g",  "h",  "i",  "j",
	"k",   "l",  "m",  "n",  "o",  "p",  "q",  "r",  "s",  "t",
	"u",   "v",  "w",  "x",  "y",  "z",  "\xc3\xa4", "\xc3\xb6",
	"\xc3\xb1", "\xc3\xbc", "\xc3\xa0",
};

static const char *gsm7_extension(unsigned int code)
{
	switch (code) {
	case 0x0a:
		return "\x0c";
	case 0x14:
		return "^";
	case 0x28:
		return "{";
	case 0x29:
		return "}";
	case 0x2f:
		return "\\";
	case 0x3c:
		return "[";
	case 0x3d:
		return "~";
	case 0x3e:
		return "]";
	case 0x40:
		return "|";
	case 0x65:
		return "\xe2\x82\xac";
	default:
		return " ";
	}
}

static bool append_text(char *out, size_t capacity, size_t *used,
			const char *text, size_t length)
{
	if (*used + length >= capacity)
		return false;
	memcpy(out + *used, text, length);
	*used += length;
	out[*used] = '\0';
	return true;
}

static size_t put_utf8(char *out, size_t capacity, size_t used,
		       unsigned int code)
{
	if (code < 0x80) {
		if (used + 1 < capacity)
			out[used++] = (char)code;
	} else if (code < 0x800) {
		if (used + 2 < capacity) {
			out[used++] = (char)(0xc0 | (code >> 6));
			out[used++] = (char)(0x80 | (code & 0x3f));
		}
	} else {
		if (used + 3 < capacity) {
			out[used++] = (char)(0xe0 | (code >> 12));
			out[used++] = (char)(0x80 | ((code >> 6) & 0x3f));
			out[used++] = (char)(0x80 | (code & 0x3f));
		}
	}
	if (used < capacity)
		out[used] = '\0';
	return used;
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static bool decode_hex(const char *hex, size_t hex_length, uint8_t *out,
		       size_t capacity, size_t *out_length)
{
	if (!hex_length || (hex_length & 1) || hex_length / 2 > capacity)
		return false;
	for (size_t i = 0; i < hex_length; i += 2) {
		int hi = hex_nibble(hex[i]);
		int lo = hex_nibble(hex[i + 1]);

		if (hi < 0 || lo < 0)
			return false;
		out[i / 2] = (uint8_t)((hi << 4) | lo);
	}
	*out_length = hex_length / 2;
	return true;
}

static unsigned int swapped_digits(uint8_t byte, bool *valid)
{
	unsigned int low = byte & 0x0f;
	unsigned int high = byte >> 4;

	if (low > 9 || high > 9) {
		*valid = false;
		return 0;
	}
	return low * 10 + high;
}

static bool decode_address(const uint8_t *pdu, size_t length, size_t *pos,
			   char *out, size_t capacity)
{
	if (*pos + 2 > length)
		return false;
	unsigned int digits = pdu[(*pos)++];
	unsigned int toa = pdu[(*pos)++];
	size_t bytes = (digits + 1) / 2;
	size_t used = 0;

	if (*pos + bytes > length || bytes > 32)
		return false;
	if ((toa & 0x70) == 0x10) {
		if (used + 1 >= capacity)
			return false;
		out[used++] = '+';
	}
	if ((toa & 0x70) == 0x50) {
		/* Alphanumeric address: GSM 7-bit packed septets. */
		unsigned int bits = digits * 4;
		unsigned int septets = (bits + 6) / 7;

		for (unsigned int i = 0; i < septets; i++) {
			unsigned int bit = i * 7;
			unsigned int value = 0;

			for (unsigned int b = 0; b < 7; b++) {
				size_t offset = (bit + b) / 8;
				unsigned int shift = (bit + b) % 8;

				if (offset < bytes &&
				    (pdu[*pos + offset] & (1u << shift)))
					value |= 1u << b;
			}
			if (value == 0x1b) {
				if (i + 1 >= septets)
					break;
				i++;
				bit = i * 7;
				value = 0;
				for (unsigned int b = 0; b < 7; b++) {
					size_t offset = (bit + b) / 8;
					unsigned int shift = (bit + b) % 8;

					if (offset < bytes &&
					    (pdu[*pos + offset] &
					     (1u << shift)))
						value |= 1u << b;
				}
				used += (size_t)snprintf(
					out + used, used < capacity ?
							   capacity - used : 0,
					"%s", gsm7_extension(value));
			} else {
				used += (size_t)snprintf(
					out + used, used < capacity ?
							   capacity - used : 0,
					"%s", gsm7_default[value & 0x7f]);
			}
			if (used >= capacity)
				return false;
		}
		*pos += bytes;
		out[used < capacity ? used : capacity - 1] = '\0';
		return true;
	}
	for (unsigned int i = 0; i < digits; i++) {
		uint8_t byte = pdu[*pos + i / 2];
		unsigned int digit = (i & 1) ? byte >> 4 : byte & 0x0f;
		char c = digit < 10 ? (char)('0' + digit) :
				      digit == 10 ? '*' :
				      digit == 11 ? '#' : '?';

		if (used + 1 >= capacity)
			return false;
		out[used++] = c;
	}
	*pos += bytes;
	out[used] = '\0';
	return true;
}

static bool decode_gsm7(const uint8_t *data, size_t length,
			unsigned int start_bit, unsigned int septets,
			char *out, size_t capacity)
{
	size_t used = 0;

	out[0] = '\0';
	for (unsigned int i = 0; i < septets; i++) {
		unsigned int bit = start_bit + i * 7;
		unsigned int value = 0;

		for (unsigned int b = 0; b < 7; b++) {
			unsigned int absolute = bit + b;

			if (absolute / 8 >= length)
				return false;
			if (data[absolute / 8] & (1u << (absolute % 8)))
				value |= 1u << b;
		}
		if (i + 1 < septets && value == 0x1b) {
			i++;
			bit = start_bit + i * 7;
			value = 0;
			for (unsigned int b = 0; b < 7; b++) {
				unsigned int absolute = bit + b;

				if (absolute / 8 >= length)
					return false;
				if (data[absolute / 8] &
				    (1u << (absolute % 8)))
					value |= 1u << b;
			}
			const char *text = gsm7_extension(value);

			if (!append_text(out, capacity, &used, text,
					 strlen(text)))
				return false;
		} else {
			const char *text = gsm7_default[value & 0x7f];

			if (!append_text(out, capacity, &used, text,
					 strlen(text)))
				return false;
		}
	}
	return true;
}

static bool decode_ucs2(const uint8_t *data, size_t length, char *out,
			size_t capacity)
{
	size_t used = 0;
	size_t i = 0;

	out[0] = '\0';
	while (i + 1 < length) {
		unsigned int code = (unsigned int)data[i] << 8 | data[i + 1];

		i += 2;
		if (code >= 0xd800 && code <= 0xdbff) {
			if (i + 1 >= length)
				break;
			unsigned int low =
				(unsigned int)data[i] << 8 | data[i + 1];

			if (low < 0xdc00 || low > 0xdfff)
				break;
			i += 2;
			code = 0x10000 + ((code - 0xd800) << 10) +
			       (low - 0xdc00);
		}
		if (code < 0x80)
			used = put_utf8(out, capacity, used, code);
		else if (code < 0x800) {
			if (used + 2 >= capacity)
				return false;
			out[used++] = (char)(0xc0 | (code >> 6));
			out[used++] = (char)(0x80 | (code & 0x3f));
			out[used] = '\0';
		} else if (code < 0x10000) {
			if (used + 3 >= capacity)
				return false;
			out[used++] = (char)(0xe0 | (code >> 12));
			out[used++] = (char)(0x80 | ((code >> 6) & 0x3f));
			out[used++] = (char)(0x80 | (code & 0x3f));
			out[used] = '\0';
		} else {
			if (used + 4 >= capacity)
				return false;
			out[used++] = (char)(0xf0 | (code >> 18));
			out[used++] = (char)(0x80 | ((code >> 12) & 0x3f));
			out[used++] = (char)(0x80 | ((code >> 6) & 0x3f));
			out[used++] = (char)(0x80 | (code & 0x3f));
			out[used] = '\0';
		}
	}
	return true;
}

static bool decode_data8(const uint8_t *data, size_t length, char *out,
			 size_t capacity)
{
	size_t used = 0;

	out[0] = '\0';
	for (size_t i = 0; i < length; i++) {
		if (data[i] < 0x80) {
			if (used + 1 >= capacity)
				return false;
			out[used++] = (char)data[i];
		} else {
			if (used + 2 >= capacity)
				return false;
			out[used++] = (char)(0xc0 | (data[i] >> 6));
			out[used++] = (char)(0x80 | (data[i] & 0x3f));
		}
	}
	out[used] = '\0';
	return true;
}

static bool decode_udh(const uint8_t *ud, size_t ud_avail,
		       struct fplinux_sms_message *message)
{
	size_t udhl = ud[0];
	size_t pos = 1;
	size_t end = 1 + udhl;

	if (end > ud_avail)
		return false;
	while (pos < end) {
		unsigned int iei;
		unsigned int len;

		if (pos + 2 > end)
			return false;
		iei = ud[pos++];
		len = ud[pos++];
		if (pos + len > end)
			return false;
		if (iei == 0x00 && len == 3) {
			unsigned int ref = ud[pos];
			unsigned int total = ud[pos + 1];
			unsigned int seq = ud[pos + 2];

			if (total > 1 && seq >= 1 && seq <= total) {
				message->concatenated = true;
				message->concat_ref = ref;
				message->concat_parts = total;
				message->concat_part = seq;
			}
		} else if (iei == 0x08 && len == 4) {
			unsigned int ref = (unsigned int)ud[pos] << 8 |
					   ud[pos + 1];
			unsigned int total = ud[pos + 2];
			unsigned int seq = ud[pos + 3];

			if (total > 1 && seq >= 1 && seq <= total) {
				message->concatenated = true;
				message->concat_ref = ref;
				message->concat_parts = total;
				message->concat_part = seq;
			}
		}
		pos += len;
	}
	return true;
}

bool fplinux_sms_decode_pdu(const char *pdu, unsigned int index, int status,
			    struct fplinux_sms_message *message)
{
	uint8_t bytes[512];
	size_t length = 0;
	size_t pos = 0;

	if (!pdu || !message ||
	    !decode_hex(pdu, strnlen(pdu, 1024), bytes, sizeof(bytes),
			&length))
		return false;
	memset(message, 0, sizeof(*message));
	message->index = index;
	message->status = status;
	if (!length || bytes[0] >= length)
		return false;
	pos = 1 + bytes[0];
	if (pos >= length)
		return false;
	unsigned int first = bytes[pos++];
	unsigned int mti = first & 3;
	bool submit = mti == 1; /* SMS-SUBMIT: stored sent/unsent message */

	if (!submit && mti != 0) /* otherwise SMS-DELIVER only */
		return false;
	if (submit) {
		if (pos >= length)
			return false;
		pos++; /* TP-MR */
	}
	if (!decode_address(bytes, length, &pos, message->address,
			    sizeof(message->address)))
		return false;
	if (pos + 2 > length)
		return false;
	pos++; /* TP-PID */
	unsigned int dcs = bytes[pos++];
	if (submit) {
		/* SMS-SUBMIT has no SCTS; skip TP-VP when present and leave
		 * the timestamp empty rather than inventing one. */
		unsigned int vpf = (first >> 3) & 3;

		if (vpf == 3) {
			if (pos + 7 > length)
				return false;
			pos += 7;
		} else if (vpf) {
			if (pos + 1 > length)
				return false;
			pos++;
		}
	} else {
		if (pos + 7 > length)
			return false;
		bool valid = true;
		unsigned int year = swapped_digits(bytes[pos], &valid);
		unsigned int month = swapped_digits(bytes[pos + 1], &valid);
		unsigned int day = swapped_digits(bytes[pos + 2], &valid);
		unsigned int hour = swapped_digits(bytes[pos + 3], &valid);
		unsigned int minute = swapped_digits(bytes[pos + 4], &valid);
		unsigned int second = swapped_digits(bytes[pos + 5], &valid);

		pos += 7;
		if (!valid || month < 1 || month > 12 || day < 1 ||
		    day > 31 || hour > 23 || minute > 59 || second > 59)
			return false;
		snprintf(message->timestamp, sizeof(message->timestamp),
			 "20%02u-%02u-%02u %02u:%02u:%02u", year, month, day,
			 hour, minute, second);
	}
	if (pos >= length)
		return false;
	unsigned int udl = bytes[pos++];
	const uint8_t *ud = bytes + pos;
	size_t ud_avail = length - pos;
	bool udh = (first & 0x40) != 0;
	unsigned int alphabet = (dcs >> 2) & 3;

	if ((dcs & 0xc0) == 0x00) {
		/* General data coding: bits 3..2 select the alphabet. */
	} else if ((dcs & 0xf0) == 0xf0) {
		alphabet = (dcs & 0x04) ? 1 : 0;
	} else {
		alphabet = 0;
	}
	if (alphabet == 3)
		alphabet = 0;
	if (udh) {
		if (!ud_avail || !ud[0] || (size_t)ud[0] + 1 > ud_avail ||
		    !decode_udh(ud, ud_avail, message))
			return false;
	}
	if (alphabet == 0) {
		unsigned int start_bit = 0;
		unsigned int septets = udl;

		if (udh) {
			unsigned int udh_bytes = (unsigned int)ud[0] + 1;
			start_bit = udh_bytes * 8;
			start_bit += (7 - start_bit % 7) % 7;
			unsigned int header_septets = start_bit / 7;

			if (header_septets > septets)
				return false;
			septets -= header_septets;
		}
		return decode_gsm7(ud, ud_avail, start_bit, septets,
				   message->text, sizeof(message->text));
	}
	unsigned int skip = 0;

	if (udh)
		skip = (unsigned int)ud[0] + 1;
	if (skip >= udl)
		return false;
	unsigned int data_length = udl - skip;

	if (skip + data_length > ud_avail)
		return false;
	if (alphabet == 2)
		return decode_ucs2(ud + skip, data_length, message->text,
				   sizeof(message->text));
	return decode_data8(ud + skip, data_length, message->text,
			    sizeof(message->text));
}

static const char *skip_spaces(const char *text)
{
	while (*text == ' ' || *text == '\t')
		++text;
	return text;
}

static void inbox_append_message(struct fplinux_sms_inbox *inbox,
				 const struct fplinux_sms_message *message)
{
	size_t slot;

	if (inbox->count >= FPLINUX_SMS_MAX_MESSAGES)
		memmove(&inbox->messages[0], &inbox->messages[1],
			(FPLINUX_SMS_MAX_MESSAGES - 1) *
				sizeof(inbox->messages[0]));
	slot = inbox->count < FPLINUX_SMS_MAX_MESSAGES ? inbox->count :
						 FPLINUX_SMS_MAX_MESSAGES - 1;
	inbox->messages[slot] = *message;
	if (inbox->count < FPLINUX_SMS_MAX_MESSAGES)
		inbox->count++;
}

static bool concat_same_group(const struct fplinux_sms_message *a,
			      const struct fplinux_sms_message *b)
{
	return a->concatenated && b->concatenated &&
	       a->concat_parts > 1 &&
	       a->concat_parts == b->concat_parts &&
	       a->concat_ref == b->concat_ref &&
	       !strcmp(a->address, b->address);
}

bool fplinux_sms_parse_cmgl(const char *response, size_t length,
			    struct fplinux_sms_inbox *inbox)
{
	char line[1024];
	size_t used = 0;
	bool ok = false;
	bool error = false;
	bool have_header = false;
	unsigned int index = 0;
	int status = 0;
	struct fplinux_sms_message *entries = NULL;
	size_t entry_count = 0;
	size_t entry_capacity = 0;
	bool *entry_used = NULL;

	if (!response || !inbox)
		return false;
	inbox->count = 0;
	for (size_t i = 0; i <= length; i++) {
		char c = i == length ? '\n' : response[i];

		if (c != '\n' && c != '\r') {
			if (used + 1 < sizeof(line))
				line[used++] = c;
			continue;
		}
		if (!used)
			continue;
		line[used] = '\0';
		used = 0;
		const char *text = line;

		if (!strcmp(line, "OK")) {
			ok = true;
			continue;
		}
		if (!strncmp(line, "ERROR", 5) ||
		    !strncmp(line, "+CMS ERROR:", 11) ||
		    !strncmp(line, "+CME ERROR:", 11)) {
			error = true;
			continue;
		}
		if (!strncmp(line, "+CMGL:", 6)) {
			have_header =
				sscanf(line + 6, " %u , %d", &index, &status) ==
				2;
			continue;
		}
		if (!have_header)
			continue;
		have_header = false;
		text = skip_spaces(text);
		struct fplinux_sms_message message;

		if (!fplinux_sms_decode_pdu(text, index, status, &message))
			continue;
		if (entry_count == entry_capacity) {
			size_t capacity = entry_capacity ? entry_capacity * 2 : 16;
			struct fplinux_sms_message *grown =
				realloc(entries, capacity * sizeof(*entries));

			if (!grown) {
				free(entries);
				return false;
			}
			entries = grown;
			entry_capacity = capacity;
		}
		entries[entry_count++] = message;
	}
	if (entry_count) {
		entry_used = calloc(entry_count, sizeof(*entry_used));
		if (!entry_used) {
			free(entries);
			return false;
		}
	}
	for (size_t i = 0; i < entry_count; i++) {
		const struct fplinux_sms_message *message = &entries[i];

		if (entry_used[i])
			continue;
		if (!concat_same_group(message, message) ||
		    message->concat_parts > 255) {
			entry_used[i] = true;
			inbox_append_message(inbox, message);
			continue;
		}
		size_t seq_index[256];
		bool complete = true;
		char merged[FPLINUX_SMS_TEXT_BYTES];
		size_t merged_len = 0;

		for (size_t k = 0; k < 256; k++)
			seq_index[k] = SIZE_MAX;
		for (size_t j = 0; j < entry_count; j++) {
			if (entry_used[j] ||
			    !concat_same_group(message, &entries[j]) ||
			    entries[j].concat_part < 1 ||
			    entries[j].concat_part > message->concat_parts)
				continue;
			size_t slot = entries[j].concat_part - 1u;

			if (seq_index[slot] == SIZE_MAX)
				seq_index[slot] = j;
		}
		for (size_t part = 0; part < message->concat_parts; part++) {
			if (seq_index[part] == SIZE_MAX) {
				complete = false;
				break;
			}
			size_t len = strlen(entries[seq_index[part]].text);

			if (merged_len + len >= sizeof(merged)) {
				complete = false;
				break;
			}
			memcpy(merged + merged_len,
			       entries[seq_index[part]].text, len);
			merged_len += len;
		}
		if (!complete) {
			entry_used[i] = true;
			inbox_append_message(inbox, message);
			continue;
		}
		merged[merged_len] = '\0';
		struct fplinux_sms_message combined =
			entries[seq_index[0]];
		combined.concatenated = true;
		combined.concat_part = 0;
		memcpy(combined.text, merged, merged_len + 1);
		for (size_t part = 0; part < message->concat_parts; part++) {
			const struct fplinux_sms_message *part_message =
				&entries[seq_index[part]];

			if (!combined.timestamp[0] &&
			    part_message->timestamp[0])
				snprintf(combined.timestamp,
					 sizeof(combined.timestamp), "%s",
					 part_message->timestamp);
			if (part_message->status == 0)
				combined.status = 0;
		}
		inbox_append_message(inbox, &combined);
		for (size_t j = 0; j < entry_count; j++)
			if (!entry_used[j] &&
			    concat_same_group(message, &entries[j]))
				entry_used[j] = true;
	}
	free(entry_used);
	free(entries);
	return ok && !error;
}

static bool tsv_escape(const char *input, size_t capacity, char *out,
		       size_t size, size_t *used)
{
	for (const char *p = input; *p; ++p) {
		const char *escape = *p == '\t' ? "\\t" :
				     *p == '\n' ? "\\n" :
				     *p == '\r' ? "\\r" :
				     *p == '\\' ? "\\\\" : NULL;
		if (escape) {
			if (*used + 2 >= size)
				return false;
			out[(*used)++] = escape[0];
			out[(*used)++] = escape[1];
		} else {
			if (*used + 1 >= size)
				return false;
			out[(*used)++] = *p;
		}
	}
	if (*used >= size)
		return false;
	out[*used] = '\0';
	(void)capacity;
	return true;
}

size_t fplinux_sms_inbox_encode(const struct fplinux_sms_inbox *inbox,
				char *buffer, size_t size)
{
	size_t used = 0;
	int n;

	if (!inbox || !buffer || !size)
		return 0;
	n = snprintf(buffer, size, "FPLINUX-SMS\t1\n");
	if (n < 0 || (size_t)n >= size)
		return 0;
	used = (size_t)n;
	for (size_t i = 0; i < inbox->count &&
			   i < FPLINUX_SMS_MAX_MESSAGES; i++) {
		const struct fplinux_sms_message *m = &inbox->messages[i];

		n = snprintf(buffer + used, size - used, "%u\t%d\t",
			     m->index, m->status);
		if (n < 0 || (size_t)n >= size - used)
			return 0;
		used += (size_t)n;
		if (!tsv_escape(m->address, sizeof(m->address), buffer, size,
				&used) ||
		    used + 1 >= size)
			return 0;
		buffer[used++] = '\t';
		if (!tsv_escape(m->timestamp, sizeof(m->timestamp), buffer, size,
				&used) ||
		    used + 1 >= size)
			return 0;
		buffer[used++] = '\t';
		if (!tsv_escape(m->text, sizeof(m->text), buffer, size,
				&used) ||
		    used + 1 >= size)
			return 0;
		buffer[used++] = '\n';
		buffer[used] = '\0';
	}
	return used;
}

static bool tsv_unescape(const char **cursor, char *out, size_t capacity,
			 bool last)
{
	const char *p = *cursor;
	size_t used = 0;

	while (*p && *p != '\t') {
		char c = *p++;

		if (c == '\\') {
			if (!*p)
				return false;
			c = *p++;
			if (c == 't')
				c = '\t';
			else if (c == 'n')
				c = '\n';
			else if (c == 'r')
				c = '\r';
			else if (c != '\\')
				return false;
		}
		if (used + 1 >= capacity)
			return false;
		out[used++] = c;
	}
	if (*p == '\t')
		*cursor = p + 1;
	else if (*p == '\0' && last)
		*cursor = p;
	else
		return false;
	out[used] = '\0';
	return true;
}

bool fplinux_sms_inbox_parse(const char *data, size_t size,
			     struct fplinux_sms_inbox *inbox)
{
	size_t start = 0;
	bool header = false;
	char line[2048];

	if (!data || !inbox)
		return false;
	inbox->count = 0;
	for (size_t i = 0; i <= size; i++) {
		if (i != size && data[i] != '\n')
			continue;
		size_t length = i - start;

		if (length && data[start + length - 1] == '\r')
			length--;
		if (!length) {
			start = i + 1;
			continue;
		}
		if (length >= sizeof(line))
			return false;
		memcpy(line, data + start, length);
		line[length] = '\0';
		start = i + 1;
		if (!header) {
			if (strcmp(line, "FPLINUX-SMS\t1"))
				return false;
			header = true;
			continue;
		}
		if (inbox->count >= FPLINUX_SMS_MAX_MESSAGES)
			continue;
		struct fplinux_sms_message *m =
			&inbox->messages[inbox->count];
		char *p = line;
		char *end;
		unsigned long index;

		errno = 0;
		index = strtoul(p, &end, 10);
		if (errno || end == p || *end != '\t' ||
		    index > UINT_MAX)
			return false;
		p = end + 1;
		errno = 0;
		long status = strtol(p, &end, 10);
		if (errno || end == p || *end != '\t' || status < 0 ||
		    status > 4)
			return false;
		p = end + 1;
		memset(m, 0, sizeof(*m));
		m->index = (unsigned int)index;
		m->status = (int)status;
		const char *cursor = p;

		if (!tsv_unescape(&cursor, m->address,
				  sizeof(m->address), false) ||
		    !tsv_unescape(&cursor, m->timestamp,
				  sizeof(m->timestamp), false) ||
		    !tsv_unescape(&cursor, m->text, sizeof(m->text), true))
			return false;
		if (*cursor)
			return false;
		inbox->count++;
	}
	return header;
}

/* Shared one-file-per-message storage and service-inbox conversion. */

const char *fplinux_sms_dir(const char *dir)
{
	return (dir && dir[0]) ? dir : FPLINUX_SMS_DEFAULT_DIR;
}

bool fplinux_sms_ensure_dir(const char *dir)
{
	struct stat st;

	dir = fplinux_sms_dir(dir);
	if (mkdir(dir, 0755) == 0)
		return true;
	if (errno != EEXIST)
		return false;
	return stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
}

void fplinux_sms_record_list_init(struct fplinux_sms_record_list *list)
{
	if (!list)
		return;
	list->items = NULL;
	list->count = 0;
	list->capacity = 0;
}

void fplinux_sms_record_list_free(struct fplinux_sms_record_list *list)
{
	if (!list)
		return;
	free(list->items);
	list->items = NULL;
	list->count = 0;
	list->capacity = 0;
}

static bool record_list_grow(struct fplinux_sms_record_list *list)
{
	size_t capacity = list->capacity ? list->capacity * 2 : 16;
	struct fplinux_sms_record *items =
		realloc(list->items, capacity * sizeof(*items));

	if (!items)
		return false;
	list->items = items;
	list->capacity = capacity;
	return true;
}

static bool record_list_append(struct fplinux_sms_record_list *list,
			       const struct fplinux_sms_record *record)
{
	if (list->count == list->capacity && !record_list_grow(list))
		return false;
	list->items[list->count++] = *record;
	return true;
}

static void sms_copy_field(char *destination, size_t capacity,
			   const char *source)
{
	size_t length;

	if (!capacity)
		return;
	if (!source)
		source = "";
	length = strlen(source);
	if (length >= capacity)
		length = capacity - 1;
	memcpy(destination, source, length);
	destination[length] = '\0';
}

static const char *record_direction_name(enum fplinux_sms_direction direction)
{
	if (direction == FPLINUX_SMS_INBOUND)
		return "in";
	if (direction == FPLINUX_SMS_OUTBOUND)
		return "out";
	return NULL;
}

static bool record_parse_direction(const char *text,
				   enum fplinux_sms_direction *direction)
{
	if (!strcmp(text, "in")) {
		*direction = FPLINUX_SMS_INBOUND;
		return true;
	}
	if (!strcmp(text, "out")) {
		*direction = FPLINUX_SMS_OUTBOUND;
		return true;
	}
	return false;
}

static const char *record_state_name(enum fplinux_sms_state state)
{
	switch (state) {
	case FPLINUX_SMS_RECEIVED:
		return "received";
	case FPLINUX_SMS_PENDING:
		return "pending";
	case FPLINUX_SMS_SENT:
		return "sent";
	case FPLINUX_SMS_FAILED:
		return "failed";
	}
	return NULL;
}

static bool record_parse_state(const char *text, enum fplinux_sms_state *state)
{
	if (!strcmp(text, "received")) {
		*state = FPLINUX_SMS_RECEIVED;
		return true;
	}
	if (!strcmp(text, "pending")) {
		*state = FPLINUX_SMS_PENDING;
		return true;
	}
	if (!strcmp(text, "sent")) {
		*state = FPLINUX_SMS_SENT;
		return true;
	}
	if (!strcmp(text, "failed")) {
		*state = FPLINUX_SMS_FAILED;
		return true;
	}
	return false;
}

static bool record_id_safe(const char *id)
{
	size_t length;

	if (!id || !id[0])
		return false;
	length = strlen(id);
	if (length >= FPLINUX_SMS_ID_BYTES)
		return false;
	if (!strcmp(id, ".") || !strcmp(id, ".."))
		return false;
	for (const char *p = id; *p; p++) {
		unsigned char c = (unsigned char)*p;

		if (!((c >= 'a' && c <= 'z') ||
		      (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '-' || c == '_'))
			return false;
	}
	return true;
}

static uint64_t record_hash_update(uint64_t hash, const void *data,
				   size_t length)
{
	const unsigned char *bytes = data;

	for (size_t i = 0; i < length; i++) {
		hash ^= bytes[i];
		hash *= UINT64_C(1099511628211);
	}
	return hash;
}

static uint64_t record_content_hash(const struct fplinux_sms_record *record)
{
	const char *direction = record_direction_name(record->direction);
	uint64_t hash = UINT64_C(14695981039346656037);

	hash = record_hash_update(hash, direction ? direction : "",
				  direction ? strlen(direction) : 0);
	hash = record_hash_update(hash, "", 1);
	hash = record_hash_update(hash, record->address,
				  strlen(record->address));
	hash = record_hash_update(hash, "", 1);
	hash = record_hash_update(hash, record->timestamp,
				  strlen(record->timestamp));
	hash = record_hash_update(hash, "", 1);
	hash = record_hash_update(hash, record->text, strlen(record->text));
	return hash;
}

static bool record_timestamp_prefix(const char *timestamp, char *prefix,
				    size_t size)
{
	static const size_t digit_positions[] = {
		0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18,
	};

	if (!timestamp || strlen(timestamp) != 19 || size < 16)
		return false;
	if (timestamp[4] != '-' || timestamp[7] != '-' ||
	    timestamp[10] != ' ' || timestamp[13] != ':' ||
	    timestamp[16] != ':')
		return false;
	for (size_t i = 0;
	     i < sizeof(digit_positions) / sizeof(digit_positions[0]); i++) {
		if (!isdigit((unsigned char)timestamp[digit_positions[i]]))
			return false;
	}
	snprintf(prefix, size, "%.4s%.2s%.2sT%.2s%.2s%.2s",
		 timestamp, timestamp + 5, timestamp + 8, timestamp + 11,
		 timestamp + 14, timestamp + 17);
	return true;
}

static void record_assign_service_id(struct fplinux_sms_record *record)
{
	char prefix[32];
	uint64_t hash;

	if (!record_timestamp_prefix(record->timestamp, prefix,
				     sizeof(prefix)))
		sms_copy_field(prefix, sizeof(prefix), "00000000T000000");
	hash = record_content_hash(record);
	snprintf(record->id, sizeof(record->id), "%s-%016llx", prefix,
		 (unsigned long long)hash);
}

static void record_assign_new_id(struct fplinux_sms_record *record)
{
	static unsigned long counter;
	char prefix[32];
	uint64_t hash;
	time_t now = time(NULL);
	struct tm broken_down;
	unsigned long sequence = ++counter;
	pid_t pid = getpid();

	if (!record_timestamp_prefix(record->timestamp, prefix,
				     sizeof(prefix))) {
		if (localtime_r(&now, &broken_down) &&
		    strftime(prefix, sizeof(prefix), "%Y%m%dT%H%M%S",
			     &broken_down)) {
			/* strftime wrote the timestamp prefix. */
		} else {
			snprintf(prefix, sizeof(prefix), "%08llx",
				 (unsigned long long)now);
		}
	}
	hash = record_content_hash(record);
	hash = record_hash_update(hash, &now, sizeof(now));
	hash = record_hash_update(hash, &pid, sizeof(pid));
	hash = record_hash_update(hash, &sequence, sizeof(sequence));
	snprintf(record->id, sizeof(record->id), "%s-%016llx", prefix,
		 (unsigned long long)hash);
}

static bool record_list_has_id(const struct fplinux_sms_record_list *list,
			       const char *id)
{
	if (!list)
		return false;
	for (size_t i = 0; i < list->count; i++) {
		if (!strcmp(list->items[i].id, id))
			return true;
	}
	return false;
}

static void record_make_id_unique(struct fplinux_sms_record *record,
				  const struct fplinux_sms_record_list *first,
				  const struct fplinux_sms_record_list *second)
{
	char base[FPLINUX_SMS_ID_BYTES];
	unsigned int suffix = 2;

	if (!record->id[0])
		record_assign_new_id(record);
	snprintf(base, sizeof(base), "%s", record->id);
	while (record_list_has_id(first, record->id) ||
	       record_list_has_id(second, record->id)) {
		char digits[12];
		size_t base_length = strlen(base);
		int written = snprintf(digits, sizeof(digits), "%u", suffix);
		size_t digits_length = written > 0 ? (size_t)written : 0;
		size_t keep = base_length;

		if (keep + 1 + digits_length >= sizeof(record->id))
			keep = sizeof(record->id) - 2 - digits_length;
		memcpy(record->id, base, keep);
		record->id[keep] = '-';
		memcpy(record->id + keep + 1, digits, digits_length);
		record->id[keep + 1 + digits_length] = '\0';
		suffix++;
	}
}

static bool append_raw(char *out, size_t size, size_t *used,
		       const char *text, size_t length)
{
	if (*used + length >= size)
		return false;
	memcpy(out + *used, text, length);
	*used += length;
	out[*used] = '\0';
	return true;
}

static bool append_printf(char *out, size_t size, size_t *used,
			  const char *format, ...)
{
	va_list arguments;
	int written;

	if (*used >= size)
		return false;
	va_start(arguments, format);
	written = vsnprintf(out + *used, size - *used, format, arguments);
	va_end(arguments);
	if (written < 0 || (size_t)written >= size - *used)
		return false;
	*used += (size_t)written;
	return true;
}

static bool append_toml_string(char *out, size_t size, size_t *used,
			       const char *value)
{
	if (!append_raw(out, size, used, "\"", 1))
		return false;
	for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
		char escape[8];
		const char *text;
		size_t length;

		switch (*p) {
		case '"':
			text = "\\\"";
			length = 2;
			break;
		case '\\':
			text = "\\\\";
			length = 2;
			break;
		case '\b':
			text = "\\b";
			length = 2;
			break;
		case '\t':
			text = "\\t";
			length = 2;
			break;
		case '\n':
			text = "\\n";
			length = 2;
			break;
		case '\f':
			text = "\\f";
			length = 2;
			break;
		case '\r':
			text = "\\r";
			length = 2;
			break;
		default:
			if (*p < 0x20 || *p == 0x7f) {
				int written = snprintf(escape, sizeof(escape),
						       "\\u%04x",
						       (unsigned int)*p);

				text = escape;
				length = written > 0 ? (size_t)written : 0;
			} else {
				escape[0] = (char)*p;
				text = escape;
				length = 1;
			}
			break;
		}
		if (!append_raw(out, size, used, text, length))
			return false;
	}
	return append_raw(out, size, used, "\"", 1);
}

static bool append_toml_key_string(char *out, size_t size, size_t *used,
				   const char *key, const char *value)
{
	return append_printf(out, size, used, "%s = ", key) &&
	       append_toml_string(out, size, used, value) &&
	       append_raw(out, size, used, "\n", 1);
}

static bool append_toml_key_integer(char *out, size_t size, size_t *used,
				    const char *key, long long value)
{
	return append_printf(out, size, used, "%s = %lld\n", key, value);
}

static bool append_toml_key_bool(char *out, size_t size, size_t *used,
				 const char *key, bool value)
{
	return append_printf(out, size, used, "%s = %s\n", key,
			     value ? "true" : "false");
}

size_t fplinux_sms_record_format(const struct fplinux_sms_record *record,
				 char *out, size_t out_size)
{
	const char *direction;
	const char *state;
	size_t used = 0;

	if (!record || !out || !out_size) {
		errno = EINVAL;
		return (size_t)-1;
	}
	direction = record_direction_name(record->direction);
	state = record_state_name(record->state);
	if (!record_id_safe(record->id) || !direction || !state) {
		errno = EINVAL;
		return (size_t)-1;
	}
	if (!append_toml_key_integer(out, out_size, &used, "version", 1) ||
	    !append_toml_key_string(out, out_size, &used, "id", record->id) ||
	    !append_toml_key_string(out, out_size, &used, "direction",
				    direction) ||
	    !append_toml_key_string(out, out_size, &used, "address",
				    record->address) ||
	    !append_toml_key_string(out, out_size, &used, "timestamp",
				    record->timestamp) ||
	    !append_toml_key_string(out, out_size, &used, "text",
				    record->text) ||
	    !append_toml_key_bool(out, out_size, &used, "read",
				  record->read) ||
	    !append_toml_key_string(out, out_size, &used, "state", state)) {
		errno = EOVERFLOW;
		return (size_t)-1;
	}
	if (record->cp_status >= 0 &&
	    !append_toml_key_integer(out, out_size, &used, "cp_status",
				     record->cp_status)) {
		errno = EOVERFLOW;
		return (size_t)-1;
	}
	if (record->cp_index > 0 &&
	    !append_toml_key_integer(out, out_size, &used, "cp_index",
				     record->cp_index)) {
		errno = EOVERFLOW;
		return (size_t)-1;
	}
	if (record->deleted &&
	    !append_toml_key_bool(out, out_size, &used, "deleted", true)) {
		errno = EOVERFLOW;
		return (size_t)-1;
	}
	return used;
}

static void skip_hspace(const char **cursor)
{
	while (**cursor == ' ' || **cursor == '\t')
		(*cursor)++;
}

static bool toml_trailing_ok(const char *cursor)
{
	skip_hspace(&cursor);
	return *cursor == '\0' || *cursor == '#';
}

static bool encode_utf8_codepoint(char *out, size_t capacity, size_t *used,
				  unsigned long code)
{
	unsigned char bytes[4];
	size_t count;

	if (code < 0x80) {
		if (code == 0)
			return false;
		bytes[0] = (unsigned char)code;
		count = 1;
	} else if (code < 0x800) {
		bytes[0] = (unsigned char)(0xc0 | (code >> 6));
		bytes[1] = (unsigned char)(0x80 | (code & 0x3f));
		count = 2;
	} else if (code < 0x10000) {
		if (code >= 0xd800 && code <= 0xdfff)
			return false;
		bytes[0] = (unsigned char)(0xe0 | (code >> 12));
		bytes[1] = (unsigned char)(0x80 | ((code >> 6) & 0x3f));
		bytes[2] = (unsigned char)(0x80 | (code & 0x3f));
		count = 3;
	} else if (code <= 0x10ffff) {
		bytes[0] = (unsigned char)(0xf0 | (code >> 18));
		bytes[1] = (unsigned char)(0x80 | ((code >> 12) & 0x3f));
		bytes[2] = (unsigned char)(0x80 | ((code >> 6) & 0x3f));
		bytes[3] = (unsigned char)(0x80 | (code & 0x3f));
		count = 4;
	} else {
		return false;
	}
	if (*used + count >= capacity)
		return false;
	memcpy(out + *used, bytes, count);
	*used += count;
	out[*used] = '\0';
	return true;
}

static bool parse_toml_string_value(const char **cursor, char *out,
				    size_t capacity)
{
	const char *p = *cursor;
	size_t used = 0;

	if (*p != '"' || !capacity)
		return false;
	p++;
	out[0] = '\0';
	while (*p && *p != '"') {
		unsigned char c = (unsigned char)*p++;

		if (c == '\\') {
			char escape = *p++;

			if (escape == '"')
				c = '"';
			else if (escape == '\\')
				c = '\\';
			else if (escape == 'b')
				c = '\b';
			else if (escape == 't')
				c = '\t';
			else if (escape == 'n')
				c = '\n';
			else if (escape == 'f')
				c = '\f';
			else if (escape == 'r')
				c = '\r';
			else if (escape == 'u' || escape == 'U') {
				size_t count = escape == 'u' ? 4 : 8;
				unsigned long code = 0;

				for (size_t i = 0; i < count; i++) {
					int nibble;

					if (!p[i])
						return false;
					nibble = hex_nibble(p[i]);
					if (nibble < 0)
						return false;
					code = (code << 4) |
					       (unsigned long)nibble;
				}
				p += count;
				if (!encode_utf8_codepoint(out, capacity, &used,
							   code))
					return false;
				continue;
			} else {
				return false;
			}
		} else if (c < 0x20 && c != '\t') {
			return false;
		} else if (c == 0x7f) {
			return false;
		}
		if (used + 1 >= capacity)
			return false;
		out[used++] = (char)c;
		out[used] = '\0';
	}
	if (*p != '"')
		return false;
	p++;
	*cursor = p;
	return true;
}

static bool parse_toml_integer(const char **cursor, long long *value)
{
	const char *p = *cursor;
	char *end;

	errno = 0;
	long long parsed = strtoll(p, &end, 10);

	if (end == p || errno == ERANGE)
		return false;
	*value = parsed;
	*cursor = end;
	return true;
}

static bool parse_toml_bool(const char **cursor, bool *value)
{
	const char *p = *cursor;

	if (!strncmp(p, "true", 4)) {
		*value = true;
		p += 4;
	} else if (!strncmp(p, "false", 5)) {
		*value = false;
		p += 5;
	} else {
		return false;
	}
	*cursor = p;
	return true;
}

static bool parse_toml_key(const char **cursor, const char **key,
			   size_t *key_length)
{
	const char *p = *cursor;
	const char *start = p;

	while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
	       (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')
		p++;
	if (p == start)
		return false;
	*key = start;
	*key_length = (size_t)(p - start);
	*cursor = p;
	return true;
}

static bool key_is(const char *key, size_t length, const char *name)
{
	return strlen(name) == length && !memcmp(key, name, length);
}

enum record_key {
	KEY_VERSION = 1u << 0,
	KEY_ID = 1u << 1,
	KEY_DIRECTION = 1u << 2,
	KEY_ADDRESS = 1u << 3,
	KEY_TIMESTAMP = 1u << 4,
	KEY_TEXT = 1u << 5,
	KEY_READ = 1u << 6,
	KEY_STATE = 1u << 7,
	KEY_CP_STATUS = 1u << 8,
	KEY_CP_INDEX = 1u << 9,
	KEY_DELETED = 1u << 10,
	KEY_REQUIRED = KEY_VERSION | KEY_ID | KEY_DIRECTION | KEY_ADDRESS |
		       KEY_TIMESTAMP | KEY_TEXT | KEY_READ | KEY_STATE,
};

static bool record_parse_line(char *line, struct fplinux_sms_record *record,
			      unsigned int *seen)
{
	const char *cursor = line;
	const char *key;
	size_t key_length;

	skip_hspace(&cursor);
	if (!*cursor || *cursor == '#')
		return true;
	if (!parse_toml_key(&cursor, &key, &key_length))
		return false;
	skip_hspace(&cursor);
	if (*cursor != '=')
		return false;
	cursor++;
	skip_hspace(&cursor);

	if (key_is(key, key_length, "version")) {
		long long value;

		if (*seen & KEY_VERSION)
			return false;
		if (!parse_toml_integer(&cursor, &value) || value != 1 ||
		    !toml_trailing_ok(cursor))
			return false;
		*seen |= KEY_VERSION;
	} else if (key_is(key, key_length, "id")) {
		if (*seen & KEY_ID)
			return false;
		if (!parse_toml_string_value(&cursor, record->id,
					     sizeof(record->id)) ||
		    !record_id_safe(record->id) || !toml_trailing_ok(cursor))
			return false;
		*seen |= KEY_ID;
	} else if (key_is(key, key_length, "direction")) {
		char value[16];

		if (*seen & KEY_DIRECTION)
			return false;
		if (!parse_toml_string_value(&cursor, value,
					     sizeof(value)) ||
		    !record_parse_direction(value, &record->direction) ||
		    !toml_trailing_ok(cursor))
			return false;
		*seen |= KEY_DIRECTION;
	} else if (key_is(key, key_length, "address")) {
		if (*seen & KEY_ADDRESS)
			return false;
		if (!parse_toml_string_value(&cursor, record->address,
					     sizeof(record->address)) ||
		    !toml_trailing_ok(cursor))
			return false;
		*seen |= KEY_ADDRESS;
	} else if (key_is(key, key_length, "timestamp")) {
		if (*seen & KEY_TIMESTAMP)
			return false;
		if (!parse_toml_string_value(&cursor, record->timestamp,
					     sizeof(record->timestamp)) ||
		    !toml_trailing_ok(cursor))
			return false;
		*seen |= KEY_TIMESTAMP;
	} else if (key_is(key, key_length, "text")) {
		if (*seen & KEY_TEXT)
			return false;
		if (!parse_toml_string_value(&cursor, record->text,
					     sizeof(record->text)) ||
		    !toml_trailing_ok(cursor))
			return false;
		*seen |= KEY_TEXT;
	} else if (key_is(key, key_length, "read")) {
		if (*seen & KEY_READ)
			return false;
		if (!parse_toml_bool(&cursor, &record->read) ||
		    !toml_trailing_ok(cursor))
			return false;
		*seen |= KEY_READ;
	} else if (key_is(key, key_length, "state")) {
		char value[16];

		if (*seen & KEY_STATE)
			return false;
		if (!parse_toml_string_value(&cursor, value,
					     sizeof(value)) ||
		    !record_parse_state(value, &record->state) ||
		    !toml_trailing_ok(cursor))
			return false;
		*seen |= KEY_STATE;
	} else if (key_is(key, key_length, "cp_status")) {
		long long value;

		if (*seen & KEY_CP_STATUS)
			return false;
		if (!parse_toml_integer(&cursor, &value) || value < -1 ||
		    value > 4 || !toml_trailing_ok(cursor))
			return false;
		record->cp_status = (int)value;
		*seen |= KEY_CP_STATUS;
	} else if (key_is(key, key_length, "cp_index")) {
		long long value;

		if (*seen & KEY_CP_INDEX)
			return false;
		if (!parse_toml_integer(&cursor, &value) || value < 0 ||
		    (unsigned long long)value > UINT_MAX ||
		    !toml_trailing_ok(cursor))
			return false;
		record->cp_index = (unsigned int)value;
		*seen |= KEY_CP_INDEX;
	} else if (key_is(key, key_length, "deleted")) {
		if (*seen & KEY_DELETED)
			return false;
		if (!parse_toml_bool(&cursor, &record->deleted) ||
		    !toml_trailing_ok(cursor))
			return false;
		*seen |= KEY_DELETED;
	} else {
		/* Unknown keys are ignored for forward compatibility. */
		return true;
	}
	return true;
}

bool fplinux_sms_record_parse(const char *data, size_t size,
			      struct fplinux_sms_record *record)
{
	char *copy;
	char *line;
	unsigned int seen = 0;
	bool ok = true;

	if (!data || !record) {
		errno = EINVAL;
		return false;
	}
	memset(record, 0, sizeof(*record));
	record->cp_status = -1;
	copy = malloc(size + 1);
	if (!copy)
		return false;
	memcpy(copy, data, size);
	copy[size] = '\0';
	line = copy;
	for (;;) {
		char *end = strchr(line, '\n');
		size_t length;

		if (end)
			*end = '\0';
		length = strlen(line);
		if (length && line[length - 1] == '\r')
			line[length - 1] = '\0';
		if (!record_parse_line(line, record, &seen)) {
			ok = false;
			break;
		}
		if (!end)
			break;
		line = end + 1;
	}
	free(copy);
	if (!ok)
		return false;
	return (seen & KEY_REQUIRED) == KEY_REQUIRED;
}

static bool read_file_buffer(const char *path, size_t max_size, char **data,
			     size_t *length)
{
	int fd;
	char *buffer;
	size_t capacity = 4096;
	size_t used = 0;

	if (!path || !data || !length) {
		errno = EINVAL;
		return false;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	if (capacity > max_size + 1)
		capacity = max_size + 1;
	buffer = malloc(capacity);
	if (!buffer) {
		close(fd);
		return false;
	}
	for (;;) {
		ssize_t count;

		if (used + 1 >= capacity) {
			size_t next = capacity * 2;
			char *grown;

			if (next > max_size + 1)
				next = max_size + 1;
			if (next <= capacity) {
				close(fd);
				free(buffer);
				errno = EFBIG;
				return false;
			}
			grown = realloc(buffer, next);
			if (!grown) {
				close(fd);
				free(buffer);
				return false;
			}
			buffer = grown;
			capacity = next;
		}
		count = read(fd, buffer + used, capacity - used - 1);
		if (count < 0 && errno == EINTR)
			continue;
		if (count < 0) {
			int saved = errno;

			close(fd);
			free(buffer);
			errno = saved;
			return false;
		}
		if (!count)
			break;
		used += (size_t)count;
		if (used > max_size) {
			close(fd);
			free(buffer);
			errno = EFBIG;
			return false;
		}
	}
	close(fd);
	buffer[used] = '\0';
	*data = buffer;
	*length = used;
	return true;
}

bool fplinux_sms_record_load_file(const char *path,
				  struct fplinux_sms_record *record)
{
	char *data;
	size_t length;
	bool ok;

	if (!path || !record) {
		errno = EINVAL;
		return false;
	}
	if (!read_file_buffer(path, SMS_RECORD_FILE_MAX, &data, &length))
		return false;
	ok = fplinux_sms_record_parse(data, length, record);
	free(data);
	return ok;
}

static bool write_file_atomic(const char *path, const char *data,
			      size_t length)
{
	char temporary[PATH_MAX];
	int written;
	int fd;
	size_t offset = 0;

	written = snprintf(temporary, sizeof(temporary), "%s.%ld.tmp", path,
			   (long)getpid());
	if (written < 0 || (size_t)written >= sizeof(temporary)) {
		errno = ENAMETOOLONG;
		return false;
	}
	fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return false;
	while (offset < length) {
		ssize_t count = write(fd, data + offset, length - offset);

		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0) {
			int saved = count < 0 ? errno : EIO;

			close(fd);
			unlink(temporary);
			errno = saved;
			return false;
		}
		offset += (size_t)count;
	}
	(void)fsync(fd);
	if (close(fd) != 0) {
		int saved = errno;

		unlink(temporary);
		errno = saved;
		return false;
	}
	if (rename(temporary, path) != 0) {
		int saved = errno;

		unlink(temporary);
		errno = saved;
		return false;
	}
	return true;
}

bool fplinux_sms_record_save(const char *dir,
			     struct fplinux_sms_record *record)
{
	char buffer[8192];
	char path[PATH_MAX];
	size_t length;
	int written;

	if (!record) {
		errno = EINVAL;
		return false;
	}
	dir = fplinux_sms_dir(dir);
	if (!record->id[0])
		record_assign_new_id(record);
	if (!record_id_safe(record->id)) {
		errno = EINVAL;
		return false;
	}
	if (!fplinux_sms_ensure_dir(dir))
		return false;
	length = fplinux_sms_record_format(record, buffer, sizeof(buffer));
	if (length == (size_t)-1)
		return false;
	written = snprintf(path, sizeof(path), "%s/%s.toml", dir, record->id);
	if (written < 0 || (size_t)written >= sizeof(path)) {
		errno = ENAMETOOLONG;
		return false;
	}
	return write_file_atomic(path, buffer, length);
}

bool fplinux_sms_record_delete(const char *dir,
			       const struct fplinux_sms_record *record)
{
	char path[PATH_MAX];
	int written;

	if (!record || !record_id_safe(record->id)) {
		errno = EINVAL;
		return false;
	}
	dir = fplinux_sms_dir(dir);
	written = snprintf(path, sizeof(path), "%s/%s.toml", dir,
			   record->id);
	if (written < 0 || (size_t)written >= sizeof(path)) {
		errno = ENAMETOOLONG;
		return false;
	}
	return unlink(path) == 0 || errno == ENOENT;
}

/* SCTS when present, otherwise the creation-time prefix of a generated id
 * ("YYYYMMDDTHHMMSS-...").  This keeps an outbound SMS-SUBMIT (which carries
 * no SCTS) ordered by when it was written. */
static void record_time_key(const struct fplinux_sms_record *record,
			    char key[16])
{
	const char *timestamp = record->timestamp;

	if (strlen(timestamp) >= 19 && timestamp[4] == '-' &&
	    timestamp[7] == '-' && timestamp[10] == ' ' &&
	    timestamp[13] == ':' && timestamp[16] == ':') {
		snprintf(key, 16, "%.4s%.2s%.2sT%.2s%.2s%.2s", timestamp,
			 timestamp + 5, timestamp + 8, timestamp + 11,
			 timestamp + 14, timestamp + 17);
		return;
	}
	if (strlen(record->id) >= 16 && record->id[8] == 'T' &&
	    record->id[15] == '-') {
		bool valid = true;

		for (size_t i = 0; i < 15; i++) {
			if (i == 8)
				continue;
			if (record->id[i] < '0' || record->id[i] > '9') {
				valid = false;
				break;
			}
		}
		if (valid) {
			memcpy(key, record->id, 15);
			key[15] = '\0';
			return;
		}
	}
	key[0] = '\0';
}

static int compare_records(const void *left, const void *right)
{
	const struct fplinux_sms_record *a = left;
	const struct fplinux_sms_record *b = right;
	char left_key[16];
	char right_key[16];
	int result;

	record_time_key(a, left_key);
	record_time_key(b, right_key);
	result = strcmp(left_key, right_key);
	if (result != 0)
		return result;
	return strcmp(a->id, b->id);
}

bool fplinux_sms_store_load(const char *dir,
			    struct fplinux_sms_record_list *list)
{
	DIR *directory;
	struct dirent *entry;
	char path[PATH_MAX];

	if (!list) {
		errno = EINVAL;
		return false;
	}
	fplinux_sms_record_list_free(list);
	fplinux_sms_record_list_init(list);
	dir = fplinux_sms_dir(dir);
	directory = opendir(dir);
	if (!directory) {
		if (errno == ENOENT)
			return true;
		return false;
	}
	while ((entry = readdir(directory)) != NULL) {
		const char *name = entry->d_name;
		size_t name_length = strlen(name);
		struct fplinux_sms_record record;
		int written;

		if (name[0] == '.')
			continue;
		if (name_length <= 5 ||
		    strcasecmp(name + name_length - 5, ".toml") != 0)
			continue;
		if (strstr(name, ".sync-conflict-"))
			continue;
		written = snprintf(path, sizeof(path), "%s/%s", dir, name);
		if (written < 0 || (size_t)written >= sizeof(path))
			continue;
		if (!fplinux_sms_record_load_file(path, &record))
			continue;
		if (record_list_has_id(list, record.id))
			continue;
		if (!record_list_append(list, &record))
			continue;
	}
	closedir(directory);
	if (list->count > 1)
		qsort(list->items, list->count, sizeof(list->items[0]),
		      compare_records);
	return true;
}

static void service_record_fields(int status,
				  enum fplinux_sms_direction *direction,
				  enum fplinux_sms_state *state, bool *read)
{
	if (status == 2) {
		*direction = FPLINUX_SMS_OUTBOUND;
		*state = FPLINUX_SMS_PENDING;
		*read = true;
	} else if (status == 3) {
		*direction = FPLINUX_SMS_OUTBOUND;
		*state = FPLINUX_SMS_SENT;
		*read = true;
	} else {
		*direction = FPLINUX_SMS_INBOUND;
		*state = FPLINUX_SMS_RECEIVED;
		*read = status != 0;
	}
}

bool fplinux_sms_service_load(const char *path,
			      struct fplinux_sms_record_list *list)
{
	struct fplinux_sms_inbox *inbox = NULL;
	char *data = NULL;
	size_t length = 0;
	bool ok;

	if (!list) {
		errno = EINVAL;
		return false;
	}
	fplinux_sms_record_list_free(list);
	fplinux_sms_record_list_init(list);
	if (!path || !path[0])
		path = FPLINUX_SMS_SERVICE_PATH;
	if (!read_file_buffer(path, SMS_SERVICE_FILE_MAX, &data, &length)) {
		if (errno == ENOENT)
			return true;
		return false;
	}
	inbox = calloc(1, sizeof(*inbox));
	if (!inbox) {
		free(data);
		return false;
	}
	ok = fplinux_sms_inbox_parse(data, length, inbox);
	free(data);
	if (!ok) {
		free(inbox);
		return false;
	}
	for (size_t i = 0; i < inbox->count; i++) {
		const struct fplinux_sms_message *message =
			&inbox->messages[i];
		struct fplinux_sms_record record;

		memset(&record, 0, sizeof(record));
		sms_copy_field(record.address, sizeof(record.address),
			       message->address);
		sms_copy_field(record.timestamp, sizeof(record.timestamp),
			       message->timestamp);
		sms_copy_field(record.text, sizeof(record.text),
			       message->text);
		service_record_fields(message->status, &record.direction,
				      &record.state, &record.read);
		record.cp_status = message->status;
		record.cp_index = message->index;
		record.deleted = false;
		record_assign_service_id(&record);
		record_make_id_unique(&record, list, NULL);
		if (!record_list_append(list, &record)) {
			fplinux_sms_record_list_free(list);
			free(inbox);
			return false;
		}
	}
	free(inbox);
	return true;
}

static bool record_same_message(const struct fplinux_sms_record *a,
				const struct fplinux_sms_record *b)
{
	if (a->direction != b->direction ||
	    strcmp(a->address, b->address) ||
	    strcmp(a->timestamp, b->timestamp))
		return false;
	if (!strcmp(a->text, b->text))
		return true;
	/* A multipart message can be published as part 1 first and later as
	 * the combined message; both carry part 1's CP index and timestamp. */
	return a->cp_index > 0 && a->cp_index == b->cp_index;
}

static ssize_t match_used_record(const struct fplinux_sms_record_list *list,
				 bool *used,
				 const struct fplinux_sms_record *record)
{
	for (size_t i = 0; i < list->count; i++) {
		if (used[i] || !record_same_message(&list->items[i], record))
			continue;
		used[i] = true;
		return (ssize_t)i;
	}
	return -1;
}

bool fplinux_sms_load_merged(const char *dir, const char *service_path,
			     struct fplinux_sms_record_list *list)
{
	struct fplinux_sms_record_list store;
	struct fplinux_sms_record_list service;
	bool *used = NULL;
	bool ok = false;
	int saved_errno = 0;

	if (!list) {
		errno = EINVAL;
		return false;
	}
	fplinux_sms_record_list_free(list);
	fplinux_sms_record_list_init(list);
	fplinux_sms_record_list_init(&store);
	fplinux_sms_record_list_init(&service);
	if (!fplinux_sms_store_load(dir, &store))
		goto done;
	if (!fplinux_sms_service_load(service_path, &service))
		goto done;
	used = calloc(store.count ? store.count : 1, sizeof(*used));
	if (!used)
		goto done;
	for (size_t i = 0; i < service.count; i++) {
		struct fplinux_sms_record record = service.items[i];
		ssize_t matched = match_used_record(&store, used, &record);

		if (matched >= 0) {
			const struct fplinux_sms_record *stored =
				&store.items[matched];

			if (stored->deleted)
				continue;
			/* Prefer the complete service text but keep the stored
			 * id and local read/deleted state.  A local outbound
			 * terminal state (sent/failed) wins over a lagging CP
			 * slot status. */
			snprintf(record.id, sizeof(record.id), "%s",
				 stored->id);
			record.read = stored->read;
			record.deleted = false;
			if (stored->direction == FPLINUX_SMS_OUTBOUND &&
			    stored->state != FPLINUX_SMS_PENDING)
				record.state = stored->state;
		} else {
			record_make_id_unique(&record, &store, list);
		}
		if (!record_list_append(list, &record))
			goto done;
	}
	for (size_t i = 0; i < store.count; i++) {
		if (used[i] || store.items[i].deleted)
			continue;
		if (!record_list_append(list, &store.items[i]))
			goto done;
	}
	if (list->count > 1)
		qsort(list->items, list->count, sizeof(list->items[0]),
		      compare_records);
	ok = true;
done:
	saved_errno = errno;
	free(used);
	fplinux_sms_record_list_free(&store);
	fplinux_sms_record_list_free(&service);
	if (!ok) {
		fplinux_sms_record_list_free(list);
		fplinux_sms_record_list_init(list);
	}
	errno = saved_errno;
	return ok;
}

int fplinux_sms_store_sync(const char *dir, const char *service_path)
{
	struct fplinux_sms_record_list store;
	struct fplinux_sms_record_list service;
	struct fplinux_sms_record_list added;
	bool *used = NULL;
	int imported = 0;
	int result = -1;
	int saved_errno = 0;

	fplinux_sms_record_list_init(&store);
	fplinux_sms_record_list_init(&service);
	fplinux_sms_record_list_init(&added);
	if (!fplinux_sms_store_load(dir, &store))
		goto done;
	if (!fplinux_sms_service_load(service_path, &service))
		goto done;
	if (!service.count) {
		result = 0;
		goto done;
	}
	if (!fplinux_sms_ensure_dir(dir))
		goto done;
	used = calloc(store.count ? store.count : 1, sizeof(*used));
	if (!used)
		goto done;
	for (size_t i = 0; i < service.count; i++) {
		const struct fplinux_sms_record *source = &service.items[i];
		struct fplinux_sms_record record;
		ssize_t matched = match_used_record(&store, used, source);
		bool text_changed = false;
		bool advance = false;

		if (matched >= 0) {
			struct fplinux_sms_record *stored =
				&store.items[matched];

			if (stored->deleted)
				continue;
			advance = stored->direction == FPLINUX_SMS_OUTBOUND &&
				  source->direction == FPLINUX_SMS_OUTBOUND &&
				  source->state == FPLINUX_SMS_SENT &&
				  stored->state != FPLINUX_SMS_SENT;
			text_changed = strcmp(stored->text, source->text) != 0;
			if (!text_changed && !advance)
				continue;
			/* Complete a multipart message or advance a sent
			 * status in place, preserving the stored id and local
			 * read state. */
			record = *source;
			snprintf(record.id, sizeof(record.id), "%s",
				 stored->id);
			record.read = stored->read;
			record.deleted = stored->deleted;
			if (stored->direction == FPLINUX_SMS_OUTBOUND &&
			    stored->state != FPLINUX_SMS_PENDING && !advance)
				record.state = stored->state;
			if (!fplinux_sms_record_save(dir, &record))
				goto done;
			*stored = record;
			continue;
		}
		record = *source;
		record_make_id_unique(&record, &store, &added);
		if (!fplinux_sms_record_save(dir, &record))
			goto done;
		if (!record_list_append(&added, &record))
			goto done;
		imported++;
	}
	result = imported;
done:
	saved_errno = errno;
	free(used);
	fplinux_sms_record_list_free(&store);
	fplinux_sms_record_list_free(&service);
	fplinux_sms_record_list_free(&added);
	errno = saved_errno;
	return result;
}

/* SMS-SUBMIT encoding for PDU-mode AT+CMGS. */

struct gsm7_char {
	uint8_t codes[2];
	size_t count;
	size_t consumed;
};

static bool gsm7_encode_char(const char *text, struct gsm7_char *encoded)
{
	static const struct {
		const char *text;
		unsigned int code;
	} extensions[] = {
		{ "\f", 0x0a },		     { "^", 0x14 },
		{ "{", 0x28 },		     { "}", 0x29 },
		{ "\\", 0x2f },		     { "[", 0x3c },
		{ "~", 0x3d },		     { "]", 0x3e },
		{ "|", 0x40 },		     { "\xe2\x82\xac", 0x65 },
	};

	for (size_t i = 0; i < sizeof(extensions) / sizeof(extensions[0]);
	     i++) {
		size_t length = strlen(extensions[i].text);

		if (!strncmp(text, extensions[i].text, length)) {
			encoded->codes[0] = 0x1b;
			encoded->codes[1] = (uint8_t)extensions[i].code;
			encoded->count = 2;
			encoded->consumed = length;
			return true;
		}
	}
	for (unsigned int code = 0; code < 128; code++) {
		const char *string;
		size_t length;

		if (code == 0x1b)
			continue;
		string = gsm7_default[code];
		length = strlen(string);
		if (!strncmp(text, string, length)) {
			encoded->codes[0] = (uint8_t)code;
			encoded->count = 1;
			encoded->consumed = length;
			return true;
		}
	}
	return false;
}

static void gsm7_measure(const char *text, bool *supported, size_t *septets)
{
	const char *cursor = text;
	size_t count = 0;

	*supported = true;
	while (*cursor) {
		struct gsm7_char encoded;

		if (!gsm7_encode_char(cursor, &encoded)) {
			*supported = false;
			break;
		}
		count += encoded.count;
		cursor += encoded.consumed;
	}
	*septets = count;
}

static bool gsm7_pack(const char *text, size_t septets, uint8_t *out,
		      size_t capacity, size_t *length)
{
	size_t bytes = (septets * 7 + 7) / 8;
	unsigned int bit = 0;
	const char *cursor = text;

	if (bytes > capacity)
		return false;
	memset(out, 0, capacity);
	while (*cursor) {
		struct gsm7_char encoded;

		if (!gsm7_encode_char(cursor, &encoded))
			return false;
		for (size_t part = 0; part < encoded.count; part++) {
			unsigned int code = encoded.codes[part];
			size_t index = bit / 8;
			unsigned int shift = bit % 8;

			if (index >= bytes)
				return false;
			out[index] |= (uint8_t)((code << shift) & 0xff);
			if (index + 1 < bytes)
				out[index + 1] |=
					(uint8_t)(code >> (8 - shift));
			bit += 7;
		}
		cursor += encoded.consumed;
	}
	*length = bytes;
	return true;
}

static bool utf8_decode_next(const char **cursor, unsigned int *codepoint)
{
	const unsigned char *p = (const unsigned char *)*cursor;
	unsigned int value;
	size_t length;

	if (p[0] < 0x80) {
		value = p[0];
		length = 1;
	} else if ((p[0] & 0xe0) == 0xc0) {
		value = (unsigned int)(p[0] & 0x1f);
		length = 2;
	} else if ((p[0] & 0xf0) == 0xe0) {
		value = (unsigned int)(p[0] & 0x0f);
		length = 3;
	} else if ((p[0] & 0xf8) == 0xf0) {
		value = (unsigned int)(p[0] & 0x07);
		length = 4;
	} else {
		return false;
	}
	for (size_t i = 1; i < length; i++) {
		if ((p[i] & 0xc0) != 0x80)
			return false;
		value = (value << 6) | (p[i] & 0x3f);
	}
	if ((length == 2 && value < 0x80) ||
	    (length == 3 && value < 0x800) ||
	    (length == 4 && value < 0x10000))
		return false;
	if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
		return false;
	*cursor += length;
	*codepoint = value;
	return true;
}

static bool ucs2_encode(const char *text, uint8_t *out, size_t capacity,
			size_t *length)
{
	const char *cursor = text;
	size_t used = 0;

	while (*cursor) {
		unsigned int code;
		unsigned int units[2];
		size_t count;

		if (!utf8_decode_next(&cursor, &code)) {
			errno = EINVAL;
			return false;
		}
		if (code <= 0xffff) {
			units[0] = code;
			count = 1;
		} else {
			unsigned int value = code - 0x10000;

			units[0] = 0xd800 + (value >> 10);
			units[1] = 0xdc00 + (value & 0x3ff);
			count = 2;
		}
		if (used + count * 2 > capacity) {
			errno = EOVERFLOW;
			return false;
		}
		for (size_t i = 0; i < count; i++) {
			out[used++] = (uint8_t)(units[i] >> 8);
			out[used++] = (uint8_t)(units[i] & 0xff);
		}
	}
	*length = used;
	return true;
}

bool fplinux_sms_normalize_address(const char *address, char *out,
				   size_t out_size)
{
	const char *cursor;
	size_t used = 0;
	size_t digits = 0;
	bool plus = false;

	if (!address || !out || out_size < 2) {
		errno = EINVAL;
		return false;
	}
	cursor = address;
	while (*cursor == ' ' || *cursor == '\t')
		cursor++;
	if (*cursor == '+') {
		plus = true;
		cursor++;
	}
	if (plus) {
		out[used++] = '+';
	}
	for (; *cursor; cursor++) {
		unsigned char c = (unsigned char)*cursor;

		if (c == ' ' || c == '\t' || c == '-' || c == '(' ||
		    c == ')' || c == '.' || c == 'p' || c == 'P' ||
		    c == 'w' || c == 'W')
			continue;
		if ((c >= '0' && c <= '9') || c == '*' || c == '#') {
			if (digits >= 20) {
				errno = EOVERFLOW;
				return false;
			}
			if (used + 1 >= out_size) {
				errno = ENAMETOOLONG;
				return false;
			}
			out[used++] = (char)c;
			digits++;
			continue;
		}
		errno = EINVAL;
		return false;
	}
	if (!digits) {
		errno = EINVAL;
		return false;
	}
	out[used] = '\0';
	return true;
}

static unsigned int sms_address_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return (unsigned int)(c - '0');
	if (c == '*')
		return 0x0a;
	if (c == '#')
		return 0x0b;
	return 0x0f;
}

static bool encode_submit_address(const char *address, uint8_t *out,
				  size_t capacity, size_t *length)
{
	bool plus = address[0] == '+';
	const char *digits = plus ? address + 1 : address;
	size_t count = strlen(digits);
	size_t bytes = (count + 1) / 2;

	if (!count || count > 20 || 2 + bytes > capacity) {
		errno = EINVAL;
		return false;
	}
	out[0] = (uint8_t)count;
	out[1] = plus ? 0x91 : 0x81;
	for (size_t i = 0; i < bytes; i++) {
		unsigned int low = sms_address_nibble(digits[i * 2]);
		unsigned int high = i * 2 + 1 < count ?
					    sms_address_nibble(digits[i * 2 + 1]) :
					    0x0f;

		out[2 + i] = (uint8_t)(low | (high << 4));
	}
	*length = 2 + bytes;
	return true;
}

size_t fplinux_sms_encode_submit_pdu(const char *address, const char *text,
				     char *out, size_t out_size,
				     size_t *cmgs_length)
{
	static const char hex[] = "0123456789ABCDEF";
	char normalized[FPLINUX_SMS_ADDRESS_BYTES];
	uint8_t pdu[256];
	uint8_t user_data[160];
	size_t user_length = 0;
	size_t septets = 0;
	size_t position = 0;
	size_t address_length = 0;
	bool gsm7 = false;
	unsigned int udl;
	uint8_t dcs;

	if (!address || !text || !out || !out_size || !text[0]) {
		errno = EINVAL;
		return 0;
	}
	if (!fplinux_sms_normalize_address(address, normalized,
					   sizeof(normalized)))
		return 0;
	gsm7_measure(text, &gsm7, &septets);
	if (gsm7) {
		if (septets > 160) {
			errno = EOVERFLOW;
			return 0;
		}
		if (!gsm7_pack(text, septets, user_data, sizeof(user_data),
			       &user_length)) {
			errno = EOVERFLOW;
			return 0;
		}
		dcs = 0x00;
		udl = (unsigned int)septets;
	} else {
		if (!ucs2_encode(text, user_data, 140, &user_length))
			return 0;
		dcs = 0x08;
		udl = (unsigned int)user_length;
	}
	pdu[position++] = 0x00; /* empty SMSC: CP uses its default */
	pdu[position++] = 0x11; /* SMS-SUBMIT, relative validity */
	pdu[position++] = 0x00; /* TP-MR */
	if (!encode_submit_address(normalized, pdu + position,
				   sizeof(pdu) - position,
				   &address_length))
		return 0;
	position += address_length;
	pdu[position++] = 0x00; /* TP-PID */
	pdu[position++] = dcs;
	pdu[position++] = 0xaa; /* TP-VP */
	pdu[position++] = (uint8_t)udl;
	if (position + user_length > sizeof(pdu)) {
		errno = EOVERFLOW;
		return 0;
	}
	memcpy(pdu + position, user_data, user_length);
	position += user_length;
	if (position * 2 + 1 > out_size) {
		errno = EOVERFLOW;
		return 0;
	}
	for (size_t i = 0; i < position; i++) {
		out[i * 2] = hex[pdu[i] >> 4];
		out[i * 2 + 1] = hex[pdu[i] & 0x0f];
	}
	out[position * 2] = '\0';
	if (cmgs_length)
		*cmgs_length = position - 1;
	return position * 2;
}
