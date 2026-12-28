/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef FPLINUX_SMS_H
#define FPLINUX_SMS_H

#include <stdbool.h>
#include <stddef.h>

#define FPLINUX_SMS_INBOX_PATH "/run/fplinux-sms/inbox"
#define FPLINUX_SMS_SERVICE_PATH FPLINUX_SMS_INBOX_PATH
#define FPLINUX_SMS_DEFAULT_DIR "/mnt/card/SMS"
#define FPLINUX_SMS_MAX_MESSAGES 128U
#define FPLINUX_SMS_ADDRESS_BYTES 64U
#define FPLINUX_SMS_TIMESTAMP_BYTES 32U
#define FPLINUX_SMS_TEXT_BYTES 512U
#define FPLINUX_SMS_ID_BYTES 64U

struct fplinux_sms_message {
	unsigned int index;
	int status;
	char address[FPLINUX_SMS_ADDRESS_BYTES];
	char timestamp[FPLINUX_SMS_TIMESTAMP_BYTES];
	char text[FPLINUX_SMS_TEXT_BYTES];
	bool concatenated;
	unsigned int concat_ref;
	unsigned int concat_parts;
	unsigned int concat_part;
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

/*
 * Decode one SMS-DELIVER or SMS-SUBMIT PDU hex string into message.
 * Concatenation UDH IEs 0x00/0x08 fill concatenated/concat_ref/concat_parts/
 * concat_part; concatenated is true only for a multipart PDU.
 */
bool fplinux_sms_decode_pdu(const char *pdu, unsigned int index, int status,
			    struct fplinux_sms_message *message);

/* Serialize and parse the shared inbox file consumed by the Messages app. */
size_t fplinux_sms_inbox_encode(const struct fplinux_sms_inbox *inbox,
				char *buffer, size_t size);
bool fplinux_sms_inbox_parse(const char *data, size_t size,
			     struct fplinux_sms_inbox *inbox);

/*
 * Shared SMS storage and service inbox.
 *
 * The modem producer publishes the transient AT inbox at
 * FPLINUX_SMS_SERVICE_PATH.  The Messages library keeps one message per
 * file in FPLINUX_SMS_DEFAULT_DIR ("<id>.toml"), so messages survive a boot
 * and can be read, edited or synchronised outside the phone.
 */
enum fplinux_sms_direction {
	FPLINUX_SMS_INBOUND,
	FPLINUX_SMS_OUTBOUND,
};

enum fplinux_sms_state {
	FPLINUX_SMS_RECEIVED,
	FPLINUX_SMS_PENDING,
	FPLINUX_SMS_SENT,
	FPLINUX_SMS_FAILED,
};

struct fplinux_sms_record {
	char id[FPLINUX_SMS_ID_BYTES];
	char address[FPLINUX_SMS_ADDRESS_BYTES];
	char timestamp[FPLINUX_SMS_TIMESTAMP_BYTES];
	char text[FPLINUX_SMS_TEXT_BYTES];
	enum fplinux_sms_direction direction;
	enum fplinux_sms_state state;
	bool read;
	bool deleted;
	int cp_status;
	unsigned int cp_index;
};

struct fplinux_sms_record_list {
	struct fplinux_sms_record *items;
	size_t count;
	size_t capacity;
};

/* Returns dir, or FPLINUX_SMS_DEFAULT_DIR when dir is NULL or empty. */
const char *fplinux_sms_dir(const char *dir);
/* Creates dir (mode 0755) if it does not exist. */
bool fplinux_sms_ensure_dir(const char *dir);

void fplinux_sms_record_list_init(struct fplinux_sms_record_list *list);
void fplinux_sms_record_list_free(struct fplinux_sms_record_list *list);

/*
 * One-record TOML codec. fplinux_sms_record_format() returns the number of
 * bytes written excluding the final NUL, or (size_t)-1 with errno set when
 * record is invalid or out_size is too small.  parse() requires the version,
 * id, direction, address, timestamp, text, read and state keys, ignores
 * unknown keys and fails on invalid syntax or a value that does not fit.
 */
bool fplinux_sms_record_parse(const char *data, size_t size,
			      struct fplinux_sms_record *record);
size_t fplinux_sms_record_format(const struct fplinux_sms_record *record,
				 char *out, size_t out_size);
bool fplinux_sms_record_load_file(const char *path,
				  struct fplinux_sms_record *record);
/*
 * Atomically writes "<dir>/<id>.toml" (temporary file, fsync, rename),
 * creating dir when needed.  Generates record->id when it is empty.
 */
bool fplinux_sms_record_save(const char *dir,
			     struct fplinux_sms_record *record);
bool fplinux_sms_record_delete(const char *dir,
			       const struct fplinux_sms_record *record);

/* Loads every valid "<id>.toml" in dir, sorted by timestamp then id. */
bool fplinux_sms_store_load(const char *dir,
			    struct fplinux_sms_record_list *list);
/*
 * Reads the modem producer's service inbox (TSV) and converts its entries to
 * records.  A missing file yields an empty list and returns true.
 */
bool fplinux_sms_service_load(const char *path,
			      struct fplinux_sms_record_list *list);
/*
 * Merges shared storage and the service inbox for display: stored records
 * except deleted tombstones, plus service entries not already stored, sorted
 * by timestamp then id.  Stored read/deleted state wins.
 */
bool fplinux_sms_load_merged(const char *dir, const char *service_path,
			     struct fplinux_sms_record_list *list);
/*
 * Imports service entries not present in shared storage as new record files,
 * preserving existing records (including tombstones and read state).  Returns
 * the number imported, or -1 on error with errno set.
 */
int fplinux_sms_store_sync(const char *dir, const char *service_path);

#endif
