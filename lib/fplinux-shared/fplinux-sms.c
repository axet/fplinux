/* SPDX-License-Identifier: GPL-2.0-only */
#define _POSIX_C_SOURCE 200809L
#include "fplinux-sms.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
		if (!ud_avail || !ud[0] || (size_t)ud[0] + 1 > ud_avail)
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
		if (inbox->count >= FPLINUX_SMS_MAX_MESSAGES)
			memmove(&inbox->messages[0], &inbox->messages[1],
				(FPLINUX_SMS_MAX_MESSAGES - 1) *
					sizeof(inbox->messages[0]));
		if (fplinux_sms_decode_pdu(
			    text, index, status,
			    &inbox->messages[inbox->count <
					     FPLINUX_SMS_MAX_MESSAGES ?
					     inbox->count :
					     FPLINUX_SMS_MAX_MESSAGES - 1]))
			inbox->count = inbox->count < FPLINUX_SMS_MAX_MESSAGES ?
					       inbox->count + 1 :
					       FPLINUX_SMS_MAX_MESSAGES;
	}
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
