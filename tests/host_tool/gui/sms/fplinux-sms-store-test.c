/* SPDX-License-Identifier: GPL-2.0-only */
#define _POSIX_C_SOURCE 200809L
#include "fplinux-sms.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool path_exists(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0;
}

static size_t count_suffix(const char *dir, const char *suffix)
{
	DIR *directory = opendir(dir);
	struct dirent *entry;
	size_t suffix_length = strlen(suffix);
	size_t count = 0;

	if (!directory)
		return 0;
	while ((entry = readdir(directory)) != NULL) {
		size_t length = strlen(entry->d_name);

		if (length > suffix_length &&
		    !strcmp(entry->d_name + length - suffix_length, suffix))
			count++;
	}
	closedir(directory);
	return count;
}

static void write_text_file(const char *path, const char *text)
{
	FILE *file = fopen(path, "wb");

	assert(file);
	assert(fwrite(text, 1, strlen(text), file) == strlen(text));
	assert(fclose(file) == 0);
}

static struct fplinux_sms_record sample_record(const char *id,
					       const char *timestamp,
					       const char *text)
{
	struct fplinux_sms_record record;

	memset(&record, 0, sizeof(record));
	if (id)
		snprintf(record.id, sizeof(record.id), "%s", id);
	snprintf(record.address, sizeof(record.address), "%s",
		 "+79013304068");
	snprintf(record.timestamp, sizeof(record.timestamp), "%s", timestamp);
	snprintf(record.text, sizeof(record.text), "%s", text);
	record.direction = FPLINUX_SMS_INBOUND;
	record.state = FPLINUX_SMS_RECEIVED;
	record.read = false;
	record.cp_status = 0;
	record.cp_index = 93;
	return record;
}

static struct fplinux_sms_message sample_message(unsigned int index,
						 int status,
						 const char *address,
						 const char *timestamp,
						 const char *text)
{
	struct fplinux_sms_message message;

	memset(&message, 0, sizeof(message));
	message.index = index;
	message.status = status;
	snprintf(message.address, sizeof(message.address), "%s", address);
	snprintf(message.timestamp, sizeof(message.timestamp), "%s",
		 timestamp);
	snprintf(message.text, sizeof(message.text), "%s", text);
	return message;
}

static size_t encode_messages(const struct fplinux_sms_message *messages,
			      size_t count, char *buffer, size_t size)
{
	static struct fplinux_sms_inbox inbox;

	memset(&inbox, 0, sizeof(inbox));
	inbox.count = count;
	for (size_t i = 0; i < count && i < FPLINUX_SMS_MAX_MESSAGES; i++)
		inbox.messages[i] = messages[i];
	size_t length = fplinux_sms_inbox_encode(&inbox, buffer, size);

	assert(length);
	return length;
}

static void test_codec(void)
{
	struct fplinux_sms_record record;
	struct fplinux_sms_record parsed;
	char buffer[8192];
	char long_document[2048];
	char overlong_text[600];
	size_t length;
	int written;

	record = sample_record("20261228T160035-0123456789abcdef",
			       "2026-12-28 16:00:35",
			       "Привет \"мир\" \\ путь\n\t\x01 end");
	record.read = true;
	record.cp_status = 1;
	record.cp_index = 42;
	record.deleted = true;
	length = fplinux_sms_record_format(&record, buffer, sizeof(buffer));
	assert(length != (size_t)-1);
	assert(strlen(buffer) == length);
	assert(fplinux_sms_record_parse(buffer, length, &parsed));
	assert(!strcmp(parsed.id, record.id));
	assert(!strcmp(parsed.address, record.address));
	assert(!strcmp(parsed.timestamp, record.timestamp));
	assert(!strcmp(parsed.text, record.text));
	assert(parsed.direction == FPLINUX_SMS_INBOUND);
	assert(parsed.state == FPLINUX_SMS_RECEIVED);
	assert(parsed.read);
	assert(parsed.deleted);
	assert(parsed.cp_status == 1);
	assert(parsed.cp_index == 42);

	errno = 0;
	assert(fplinux_sms_record_format(&record, buffer, 20) ==
	       (size_t)-1);
	assert(errno == EOVERFLOW);

	record.id[0] = '/';
	errno = 0;
	assert(fplinux_sms_record_format(&record, buffer, sizeof(buffer)) ==
	       (size_t)-1);
	assert(errno == EINVAL);
	record.id[0] = 'a';
	record.id[1] = '\0';
	record.direction = (enum fplinux_sms_direction)7;
	errno = 0;
	assert(fplinux_sms_record_format(&record, buffer, sizeof(buffer)) ==
	       (size_t)-1);
	assert(errno == EINVAL);

	static const char *const handwritten =
		"# comment\r\n"
		"version = 1\r\n"
		"id = \"hand-1\" # trailing comment\r\n"
		"direction = \"out\"\r\n"
		"address = \"+1\"\r\n"
		"timestamp = \"\"\r\n"
		"text = \"caf\\u00e9 \\n line\"\r\n"
		"read = false\r\n"
		"state = \"pending\"\r\n"
		"unknown = \"ignored\"\r\n"
		"cp_index = 7\r\n";
	assert(fplinux_sms_record_parse(handwritten, strlen(handwritten),
					&parsed));
	assert(!strcmp(parsed.id, "hand-1"));
	assert(!strcmp(parsed.address, "+1"));
	assert(!strcmp(parsed.timestamp, ""));
	assert(!strcmp(parsed.text, "caf\xc3\xa9 \n line"));
	assert(parsed.direction == FPLINUX_SMS_OUTBOUND);
	assert(parsed.state == FPLINUX_SMS_PENDING);
	assert(!parsed.read);
	assert(!parsed.deleted);
	assert(parsed.cp_status == -1);
	assert(parsed.cp_index == 7);

	static const char *const invalid_documents[] = {
		/* missing text */
		"version = 1\nid = \"a\"\ndirection = \"in\"\n"
		"address = \"+1\"\ntimestamp = \"\"\nread = false\n"
		"state = \"received\"\n",
		/* wrong version */
		"version = 2\nid = \"a\"\ndirection = \"in\"\n"
		"address = \"+1\"\ntimestamp = \"\"\ntext = \"x\"\n"
		"read = false\nstate = \"received\"\n",
		/* unsafe id */
		"version = 1\nid = \"bad/id\"\ndirection = \"in\"\n"
		"address = \"+1\"\ntimestamp = \"\"\ntext = \"x\"\n"
		"read = false\nstate = \"received\"\n",
		/* unknown direction */
		"version = 1\nid = \"a\"\ndirection = \"sideways\"\n"
		"address = \"+1\"\ntimestamp = \"\"\ntext = \"x\"\n"
		"read = false\nstate = \"received\"\n",
		/* unknown state */
		"version = 1\nid = \"a\"\ndirection = \"in\"\n"
		"address = \"+1\"\ntimestamp = \"\"\ntext = \"x\"\n"
		"read = false\nstate = \"unknown\"\n",
		/* non-bool read */
		"version = 1\nid = \"a\"\ndirection = \"in\"\n"
		"address = \"+1\"\ntimestamp = \"\"\ntext = \"x\"\n"
		"read = 1\nstate = \"received\"\n",
		/* invalid escape */
		"version = 1\nid = \"a\"\ndirection = \"in\"\n"
		"address = \"+1\"\ntimestamp = \"\"\ntext = \"bad \\q\"\n"
		"read = false\nstate = \"received\"\n",
		/* unterminated string */
		"version = 1\nid = \"a\"\ndirection = \"in\"\n"
		"address = \"+1\"\ntimestamp = \"\"\ntext = \"oops\n"
		"read = false\nstate = \"received\"\n",
		/* duplicate key */
		"version = 1\nid = \"a\"\ndirection = \"in\"\n"
		"address = \"+1\"\ntimestamp = \"\"\ntext = \"x\"\n"
		"read = false\nread = true\nstate = \"received\"\n",
		/* cp_status out of range */
		"version = 1\nid = \"a\"\ndirection = \"in\"\n"
		"address = \"+1\"\ntimestamp = \"\"\ntext = \"x\"\n"
		"read = false\nstate = \"received\"\ncp_status = 9\n",
	};
	for (size_t i = 0;
	     i < sizeof(invalid_documents) / sizeof(invalid_documents[0]);
	     i++) {
		assert(!fplinux_sms_record_parse(invalid_documents[i],
						 strlen(invalid_documents[i]),
						 &parsed));
	}

	memset(overlong_text, 'x', sizeof(overlong_text) - 1);
	overlong_text[sizeof(overlong_text) - 1] = '\0';
	written = snprintf(long_document, sizeof(long_document),
			   "version = 1\nid = \"a\"\ndirection = \"in\"\n"
			   "address = \"+1\"\ntimestamp = \"\"\n"
			   "text = \"%s\"\nread = false\n"
			   "state = \"received\"\n",
			   overlong_text);
	assert(written > 0 && (size_t)written < sizeof(long_document));
	assert(!fplinux_sms_record_parse(long_document, (size_t)written,
					 &parsed));
}

static void test_save_load(const char *root)
{
	char dir[512];
	char path[768];
	struct fplinux_sms_record first;
	struct fplinux_sms_record second;
	struct fplinux_sms_record loaded;
	struct fplinux_sms_record invalid_record;
	struct fplinux_sms_record_list list;

	snprintf(dir, sizeof(dir), "%s/storage", root);
	fplinux_sms_record_list_init(&list);
	assert(fplinux_sms_store_load(dir, &list));
	assert(list.count == 0);
	fplinux_sms_record_list_free(&list);

	first = sample_record(NULL, "2026-12-28 16:00:35", "first");
	assert(!first.id[0]);
	assert(fplinux_sms_record_save(dir, &first));
	assert(first.id[0]);
	assert(count_suffix(dir, ".toml") == 1);
	assert(count_suffix(dir, ".tmp") == 0);
	snprintf(path, sizeof(path), "%s/%s.toml", dir, first.id);
	assert(path_exists(path));
	assert(fplinux_sms_record_load_file(path, &loaded));
	assert(!strcmp(loaded.id, first.id));
	assert(!strcmp(loaded.text, "first"));
	assert(loaded.cp_status == 0);
	assert(loaded.cp_index == 93);
	assert(!loaded.deleted);

	second = sample_record("second-record", "2026-12-27 09:00:00",
			       "second");
	assert(fplinux_sms_record_save(dir, &second));
	assert(count_suffix(dir, ".toml") == 2);

	snprintf(path, sizeof(path), "%s/bad.toml", dir);
	write_text_file(path, "version = 1\nid = \"bad/id\"\n");
	snprintf(path, sizeof(path), "%s/.hidden.toml", dir);
	write_text_file(path, "ignored\n");
	snprintf(path, sizeof(path), "%s/notes.txt", dir);
	write_text_file(path, "ignored\n");
	snprintf(path, sizeof(path), "%s/stale.toml.tmp", dir);
	write_text_file(path, "ignored\n");
	snprintf(path, sizeof(path), "%s/second-record.sync-conflict-2026.toml",
		 dir);
	write_text_file(path, "version = 1\nid = \"second-record\"\n");

	assert(fplinux_sms_store_load(dir, &list));
	assert(list.count == 2);
	assert(!strcmp(list.items[0].id, "second-record"));
	assert(!strcmp(list.items[1].id, first.id));
	fplinux_sms_record_list_free(&list);

	assert(fplinux_sms_record_delete(dir, &second));
	snprintf(path, sizeof(path), "%s/second-record.toml", dir);
	assert(!path_exists(path));
	assert(fplinux_sms_record_delete(dir, &second));

	invalid_record = sample_record("bad/id", "2026-12-28 16:00:35", "x");
	errno = 0;
	assert(!fplinux_sms_record_save(dir, &invalid_record));
	assert(errno == EINVAL);
	assert(fplinux_sms_record_save(dir, &first));
}

static void test_service_and_sync(const char *root)
{
	char inbox_path[600];
	char bad_inbox[600];
	char store_dir[600];
	char fresh_dir[600];
	char partial_dir[600];
	char buffer[65536];
	struct fplinux_sms_message messages[6];
	struct fplinux_sms_message extended[7];
	struct fplinux_sms_record_list service;
	struct fplinux_sms_record_list store;
	struct fplinux_sms_record_list merged;
	char first_id[FPLINUX_SMS_ID_BYTES];
	char deleted_id[FPLINUX_SMS_ID_BYTES];
	int imported;

	fplinux_sms_record_list_init(&service);
	fplinux_sms_record_list_init(&store);
	fplinux_sms_record_list_init(&merged);
	snprintf(inbox_path, sizeof(inbox_path), "%s/inbox", root);
	snprintf(bad_inbox, sizeof(bad_inbox), "%s/bad-inbox", root);
	snprintf(store_dir, sizeof(store_dir), "%s/store", root);
	snprintf(fresh_dir, sizeof(fresh_dir), "%s/fresh", root);
	snprintf(partial_dir, sizeof(partial_dir), "%s/partial", root);

	messages[0] = sample_message(1, 0, "+111", "2026-12-28 10:00:00",
				     "one");
	messages[1] = sample_message(2, 1, "+111", "2026-12-28 10:01:00",
				     "two");
	messages[2] = sample_message(3, 2, "+222", "", "draft");
	messages[3] = sample_message(4, 3, "+222", "", "sent");
	messages[4] = sample_message(5, 0, "+333", "2026-12-28 10:02:00",
				     "dup");
	messages[5] = sample_message(6, 0, "+333", "2026-12-28 10:02:00",
				     "dup");
	(void)encode_messages(messages, 6, buffer, sizeof(buffer));
	write_text_file(inbox_path, buffer);

	assert(fplinux_sms_service_load(inbox_path, &service));
	assert(service.count == 6);
	assert(service.items[0].direction == FPLINUX_SMS_INBOUND);
	assert(service.items[0].state == FPLINUX_SMS_RECEIVED);
	assert(!service.items[0].read);
	assert(service.items[0].cp_status == 0);
	assert(service.items[0].cp_index == 1);
	assert(service.items[1].direction == FPLINUX_SMS_INBOUND);
	assert(service.items[1].read);
	assert(service.items[2].direction == FPLINUX_SMS_OUTBOUND);
	assert(service.items[2].state == FPLINUX_SMS_PENDING);
	assert(!strcmp(service.items[2].timestamp, ""));
	assert(service.items[3].direction == FPLINUX_SMS_OUTBOUND);
	assert(service.items[3].state == FPLINUX_SMS_SENT);
	assert(!strcmp(service.items[4].text, "dup"));
	assert(!strcmp(service.items[5].text, "dup"));
	assert(strcmp(service.items[4].id, service.items[5].id) != 0);
	for (size_t i = 0; i < service.count; i++)
		assert(service.items[i].id[0]);
	{
		char ids[6][FPLINUX_SMS_ID_BYTES];
		struct fplinux_sms_record_list again;

		for (size_t i = 0; i < service.count; i++)
			snprintf(ids[i], sizeof(ids[i]), "%s",
				 service.items[i].id);
		assert(fplinux_sms_service_load(inbox_path, &again));
		assert(again.count == 6);
		for (size_t i = 0; i < again.count; i++)
			assert(!strcmp(ids[i], again.items[i].id));
		fplinux_sms_record_list_free(&again);
	}
	fplinux_sms_record_list_free(&service);

	assert(fplinux_sms_service_load("/nonexistent-sms-inbox", &service));
	assert(service.count == 0);
	fplinux_sms_record_list_free(&service);

	imported = fplinux_sms_store_sync(store_dir, inbox_path);
	assert(imported == 6);
	assert(count_suffix(store_dir, ".toml") == 6);
	assert(fplinux_sms_store_sync(store_dir, inbox_path) == 0);
	assert(count_suffix(store_dir, ".toml") == 6);

	assert(fplinux_sms_store_load(store_dir, &store));
	assert(store.count == 6);
	first_id[0] = '\0';
	deleted_id[0] = '\0';
	for (size_t i = 0; i < store.count; i++) {
		if (!strcmp(store.items[i].text, "one")) {
			assert(!store.items[i].read);
			store.items[i].read = true;
			assert(fplinux_sms_record_save(store_dir,
						       &store.items[i]));
			snprintf(first_id, sizeof(first_id), "%s",
				 store.items[i].id);
		}
		if (!deleted_id[0] && !strcmp(store.items[i].text, "dup")) {
			store.items[i].deleted = true;
			assert(fplinux_sms_record_save(store_dir,
						       &store.items[i]));
			snprintf(deleted_id, sizeof(deleted_id), "%s",
				 store.items[i].id);
		}
	}
	assert(first_id[0] && deleted_id[0]);
	fplinux_sms_record_list_free(&store);
	assert(count_suffix(store_dir, ".toml") == 6);

	assert(fplinux_sms_store_sync(store_dir, inbox_path) == 0);
	assert(fplinux_sms_store_load(store_dir, &store));
	assert(store.count == 6);
	for (size_t i = 0; i < store.count; i++) {
		if (!strcmp(store.items[i].id, first_id))
			assert(store.items[i].read);
		if (!strcmp(store.items[i].id, deleted_id))
			assert(store.items[i].deleted);
	}
	fplinux_sms_record_list_free(&store);

	assert(fplinux_sms_load_merged(store_dir, inbox_path, &merged));
	assert(merged.count == 5);
	for (size_t i = 0; i < merged.count; i++) {
		assert(strcmp(merged.items[i].id, deleted_id) != 0);
		if (!strcmp(merged.items[i].id, first_id))
			assert(merged.items[i].read);
		if (i > 0)
			assert(strcmp(merged.items[i - 1].timestamp,
				      merged.items[i].timestamp) <= 0);
	}
	fplinux_sms_record_list_free(&merged);

	for (size_t i = 0; i < 6; i++)
		extended[i] = messages[i];
	extended[6] = sample_message(7, 0, "+444", "2026-12-28 10:03:00",
				     "new");
	(void)encode_messages(extended, 7, buffer, sizeof(buffer));
	write_text_file(inbox_path, buffer);
	assert(fplinux_sms_store_sync(store_dir, inbox_path) == 1);
	assert(count_suffix(store_dir, ".toml") == 7);
	assert(fplinux_sms_store_sync(store_dir, inbox_path) == 0);

	assert(fplinux_sms_load_merged(fresh_dir, inbox_path, &merged));
	assert(merged.count == 7);
	for (size_t i = 1; i < merged.count; i++)
		assert(strcmp(merged.items[i - 1].timestamp,
			      merged.items[i].timestamp) <= 0);
	fplinux_sms_record_list_free(&merged);

	assert(fplinux_sms_load_merged(store_dir, "/nonexistent-sms-inbox",
				       &merged));
	assert(merged.count == 6);
	fplinux_sms_record_list_free(&merged);

	{
		struct fplinux_sms_message partial;
		char partial_id[FPLINUX_SMS_ID_BYTES];

		partial = sample_message(50, 0, "+555",
					 "2026-12-28 10:04:00", "part one ");
		(void)encode_messages(&partial, 1, buffer, sizeof(buffer));
		write_text_file(inbox_path, buffer);
		assert(fplinux_sms_store_sync(partial_dir, inbox_path) == 1);
		assert(count_suffix(partial_dir, ".toml") == 1);
		assert(fplinux_sms_store_load(partial_dir, &store));
		assert(store.count == 1);
		assert(!strcmp(store.items[0].text, "part one "));
		snprintf(partial_id, sizeof(partial_id), "%s", store.items[0].id);
		store.items[0].read = true;
		assert(fplinux_sms_record_save(partial_dir, &store.items[0]));
		fplinux_sms_record_list_free(&store);

		partial = sample_message(50, 0, "+555",
					 "2026-12-28 10:04:00",
					 "part one part two");
		(void)encode_messages(&partial, 1, buffer, sizeof(buffer));
		write_text_file(inbox_path, buffer);
		assert(fplinux_sms_store_sync(partial_dir, inbox_path) == 0);
		assert(count_suffix(partial_dir, ".toml") == 1);
		assert(fplinux_sms_store_load(partial_dir, &store));
		assert(store.count == 1);
		assert(!strcmp(store.items[0].id, partial_id));
		assert(!strcmp(store.items[0].text, "part one part two"));
		assert(store.items[0].read);
		fplinux_sms_record_list_free(&store);
		assert(fplinux_sms_load_merged(partial_dir, inbox_path,
					       &merged));
		assert(merged.count == 1);
		assert(!strcmp(merged.items[0].id, partial_id));
		assert(!strcmp(merged.items[0].text, "part one part two"));
		assert(merged.items[0].read);
		fplinux_sms_record_list_free(&merged);
	}

	write_text_file(bad_inbox, "not an inbox\n");
	assert(!fplinux_sms_service_load(bad_inbox, &service));
	assert(fplinux_sms_store_sync(store_dir, bad_inbox) == -1);
	assert(!fplinux_sms_load_merged(store_dir, bad_inbox, &merged));
}

static void test_outbound_state(const char *root)
{
	char dir[512];
	char inbox_path[600];
	char buffer[4096];
	char record_id[FPLINUX_SMS_ID_BYTES];
	struct fplinux_sms_record record;
	struct fplinux_sms_record_list store;
	struct fplinux_sms_record_list merged;
	struct fplinux_sms_message message;

	fplinux_sms_record_list_init(&store);
	fplinux_sms_record_list_init(&merged);
	snprintf(dir, sizeof(dir), "%s/outbound", root);
	snprintf(inbox_path, sizeof(inbox_path), "%s/outbound-inbox", root);
	record = sample_record(NULL, "", "reply text");
	snprintf(record.address, sizeof(record.address), "%s", "+999");
	record.direction = FPLINUX_SMS_OUTBOUND;
	record.state = FPLINUX_SMS_PENDING;
	record.read = true;
	record.cp_status = -1;
	record.cp_index = 0;
	assert(fplinux_sms_record_save(dir, &record));
	snprintf(record_id, sizeof(record_id), "%s", record.id);

	/* The CP lists the sent SMS-SUBMIT with status 3 (sent). */
	message = sample_message(9, 3, "+999", "", "reply text");
	(void)encode_messages(&message, 1, buffer, sizeof(buffer));
	write_text_file(inbox_path, buffer);
	assert(fplinux_sms_store_sync(dir, inbox_path) == 0);
	assert(fplinux_sms_store_load(dir, &store));
	assert(store.count == 1);
	assert(!strcmp(store.items[0].id, record_id));
	assert(store.items[0].state == FPLINUX_SMS_SENT);
	assert(store.items[0].read);
	fplinux_sms_record_list_free(&store);

	/* A lagging CP status 2 must not downgrade the local sent state. */
	message = sample_message(9, 2, "+999", "", "reply text");
	(void)encode_messages(&message, 1, buffer, sizeof(buffer));
	write_text_file(inbox_path, buffer);
	assert(fplinux_sms_store_sync(dir, inbox_path) == 0);
	assert(fplinux_sms_store_load(dir, &store));
	assert(store.count == 1);
	assert(store.items[0].state == FPLINUX_SMS_SENT);
	fplinux_sms_record_list_free(&store);
	assert(fplinux_sms_load_merged(dir, inbox_path, &merged));
	assert(merged.count == 1);
	assert(merged.items[0].state == FPLINUX_SMS_SENT);
	fplinux_sms_record_list_free(&merged);
}

int main(int argc, char **argv)
{
	char root[] = "/tmp/fplinux-sms-store-test-XXXXXX";
	const char *directory;

	if (argc > 1) {
		directory = argv[1];
	} else {
		assert(mkdtemp(root));
		directory = root;
	}
	test_codec();
	test_save_load(directory);
	test_service_and_sync(directory);
	test_outbound_state(directory);
	puts("PASS: SMS TOML records, service inbox and shared storage sync");
	if (argc <= 1)
		(void)rmdir(root);
	return 0;
}
