/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "fplinux-cli.h"
#include "fplinux-contacts.h"
#include "fplinux-sms.h"

#include <fplinux/fplinux-ui.h>
#include <fplinux/fplinux-ui-screen.h>
#include <fplinux/fplinux-ui-text.h>

#include <errno.h>
#include <libintl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define APP_ID "org.fplinux.messages"
#define SMS_SEND_PORT 4750
#define SMS_SEND_TIMEOUT_SECONDS 120
#define _(text) gettext(text)

enum command {
	CMD_REFRESH = 1,
	CMD_BACK,
	CMD_REPLY,
	CMD_DELETE,
	CMD_SEND,
	CMD_CONFIRM_DELETE,
	CMD_CANCEL_DELETE,
};

enum send_state {
	SEND_NONE,
	SEND_CONNECTING,
	SEND_PROMPT,
	SEND_RESULT,
};

struct sms_thread {
	/* First address seen for this peer; used for matching and display. */
	char address[FPLINUX_SMS_ADDRESS_BYTES];
	/* Ascending indices into app->records, oldest first. */
	size_t *records;
	size_t count;
	size_t capacity;
};

struct messages_app {
	struct fplinux_ui *ui;
	struct fplinux_ui_screen *list;
	struct fplinux_ui_screen *thread_list;
	struct fplinux_sms_record_list records;
	struct fplinux_contact_list contacts;
	struct sms_thread *threads;
	size_t thread_count;
	size_t thread_capacity;
	size_t current_thread;
	bool contacts_loaded;
	bool activation_seen;
	int inbox_fd;
	int inbox_wd;
	int run_wd;
	bool inbox_watched;
	struct fplinux_ui_screen *view_screen;
	struct fplinux_ui_screen *compose_screen;
	struct fplinux_ui_screen *send_alert;
	char view_record_id[FPLINUX_SMS_ID_BYTES];
	char view_address[FPLINUX_SMS_ADDRESS_BYTES];
	bool reply_from_view;
	size_t compose_to_item;
	size_t compose_text_item;
	char send_record_id[FPLINUX_SMS_ID_BYTES];
	char send_pdu[400];
	size_t send_pdu_len;
	int send_fd;
	int send_timer_fd;
	enum send_state send_state;
	char send_out[600];
	size_t send_out_len;
	size_t send_out_sent;
	char send_in[2560];
	size_t send_in_len;
};

static void screen_add_cmd(struct messages_app *app,
			   struct fplinux_ui_screen *screen, int id,
			   enum fplinux_ui_command_type type, const char *label,
			   const char *icon_name, int priority)
{
	struct fplinux_ui_command cmd = {
		.id = id,
		.type = type,
		.label = label,
		.priority = priority,
	};

	if (icon_name)
		cmd.icon = fplinux_ui_glyph(app->ui, icon_name,
					    FPLINUX_UI_GLYPH_ROW);
	fplinux_ui_screen_add_command(screen, &cmd);
}

static const char *record_title(struct messages_app *app,
				const struct fplinux_sms_record *record,
				const struct fplinux_contact **contact_out)
{
	const struct fplinux_contact *contact = NULL;

	if (record->address[0])
		contact = fplinux_contact_list_lookup_number(&app->contacts,
							     record->address);
	if (contact_out)
		*contact_out = contact;
	if (contact && contact->fn[0])
		return contact->fn;
	return record->address[0] ? record->address : _("Unknown");
}

static const char *thread_title(struct messages_app *app,
				const struct sms_thread *thread,
				const struct fplinux_contact **contact_out)
{
	const struct fplinux_contact *contact = NULL;

	if (thread->address[0])
		contact = fplinux_contact_list_lookup_number(&app->contacts,
							     thread->address);
	if (contact_out)
		*contact_out = contact;
	if (contact && contact->fn[0])
		return contact->fn;
	return thread->address[0] ? thread->address : _("Unknown");
}

/* Sort key: the SCTS timestamp, or the creation-time prefix of a generated
 * id when the SMS-SUBMIT has no SCTS. */
static void record_sort_key(const struct fplinux_sms_record *record,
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

/* Returns the stored timestamp, its generated id prefix as a display time,
 * or NULL when neither is known. */
static const char *record_date(const struct fplinux_sms_record *record,
			       char *buffer, size_t size)
{
	if (record->timestamp[0])
		return record->timestamp;
	if (strlen(record->id) >= 16 && record->id[8] == 'T' &&
	    record->id[15] == '-') {
		bool valid = true;
		bool nonzero = false;

		for (size_t i = 0; i < 15; i++) {
			if (i == 8)
				continue;
			if (record->id[i] < '0' || record->id[i] > '9') {
				valid = false;
				break;
			}
			if (record->id[i] != '0')
				nonzero = true;
		}
		if (valid && nonzero) {
			snprintf(buffer, size, "%.4s-%.2s-%.2s %.2s:%.2s:%.2s",
				 record->id, record->id + 4, record->id + 6,
				 record->id + 9, record->id + 11,
				 record->id + 13);
			return buffer;
		}
	}
	return NULL;
}

static const char *record_state_label(const struct fplinux_sms_record *record)
{
	if (record->direction == FPLINUX_SMS_INBOUND)
		return _("Received");
	switch (record->state) {
	case FPLINUX_SMS_PENDING:
		return _("Sending");
	case FPLINUX_SMS_FAILED:
		return _("Failed");
	case FPLINUX_SMS_SENT:
	default:
		return _("Sent");
	}
}

/* Compare normalized numbers like libcontacts; alphanumeric senders match
 * only when their text is identical. */
static bool thread_address_match(const char *left, const char *right)
{
	char left_normal[FPLINUX_CONTACTS_NUMBER_BYTES];
	char right_normal[FPLINUX_CONTACTS_NUMBER_BYTES];

	fplinux_contacts_normalize_number(left, left_normal,
					  sizeof(left_normal));
	fplinux_contacts_normalize_number(right, right_normal,
					  sizeof(right_normal));
	if (left_normal[0] && right_normal[0])
		return fplinux_contacts_number_match(left, right);
	if (!left_normal[0] && !right_normal[0])
		return strcmp(left, right) == 0;
	return false;
}

static void clear_threads(struct messages_app *app)
{
	for (size_t i = 0; i < app->thread_count; i++)
		free(app->threads[i].records);
	free(app->threads);
	app->threads = NULL;
	app->thread_count = 0;
	app->thread_capacity = 0;
}

static size_t find_thread(const struct messages_app *app,
			  const char *address)
{
	for (size_t i = 0; i < app->thread_count; i++) {
		if (thread_address_match(app->threads[i].address, address))
			return i;
	}
	return SIZE_MAX;
}

static struct sms_thread *add_thread(struct messages_app *app,
				     const char *address)
{
	struct sms_thread *thread;

	if (app->thread_count == app->thread_capacity) {
		size_t capacity = app->thread_capacity ?
					  app->thread_capacity * 2 : 8;
		struct sms_thread *threads =
			realloc(app->threads, capacity * sizeof(*threads));

		if (!threads)
			return NULL;
		app->threads = threads;
		app->thread_capacity = capacity;
	}
	thread = &app->threads[app->thread_count++];
	memset(thread, 0, sizeof(*thread));
	snprintf(thread->address, sizeof(thread->address), "%s", address);
	return thread;
}

static bool thread_add_record(struct sms_thread *thread, size_t index)
{
	if (thread->count == thread->capacity) {
		size_t capacity = thread->capacity ? thread->capacity * 2 : 8;
		size_t *records =
			realloc(thread->records, capacity * sizeof(*records));

		if (!records)
			return false;
		thread->records = records;
		thread->capacity = capacity;
	}
	thread->records[thread->count++] = index;
	return true;
}

static int compare_thread_latest(const struct messages_app *app,
				 const struct sms_thread *left,
				 const struct sms_thread *right)
{
	const struct fplinux_sms_record *a =
		&app->records.items[left->records[left->count - 1]];
	const struct fplinux_sms_record *b =
		&app->records.items[right->records[right->count - 1]];
	char left_key[16];
	char right_key[16];
	int result;

	record_sort_key(a, left_key);
	record_sort_key(b, right_key);
	result = strcmp(left_key, right_key);
	if (result != 0)
		return result;
	return strcmp(a->id, b->id);
}

static void build_threads(struct messages_app *app)
{
	clear_threads(app);
	for (size_t i = 0; i < app->records.count; i++) {
		const struct fplinux_sms_record *record =
			&app->records.items[i];
		size_t thread_index = find_thread(app, record->address);
		struct sms_thread *thread;

		if (thread_index < app->thread_count) {
			thread = &app->threads[thread_index];
			thread_add_record(thread, i);
			continue;
		}
		thread = add_thread(app, record->address);
		if (!thread)
			continue;
		if (!thread_add_record(thread, i)) {
			app->thread_count--;
			continue;
		}
	}
	/* Newest conversation first. Records are already oldest first per
	 * thread, so the last index holds its latest message. */
	for (size_t i = 1; i < app->thread_count; i++) {
		struct sms_thread key = app->threads[i];
		size_t position = i;

		while (position > 0 &&
		       compare_thread_latest(app, &app->threads[position - 1],
					     &key) < 0) {
			app->threads[position] = app->threads[position - 1];
			position--;
		}
		app->threads[position] = key;
	}
}

static bool thread_has_unread(const struct messages_app *app,
			      const struct sms_thread *thread)
{
	for (size_t i = 0; i < thread->count; i++) {
		const struct fplinux_sms_record *record =
			&app->records.items[thread->records[i]];

		if (record->direction == FPLINUX_SMS_INBOUND && !record->read)
			return true;
	}
	return false;
}

static void load_messages(struct messages_app *app)
{
	if (!fplinux_sms_load_merged(NULL, FPLINUX_SMS_SERVICE_PATH,
				     &app->records))
		perror("fplinux-messages: load");
	build_threads(app);
}

static void sync_messages(struct messages_app *app)
{
	int stored;

	(void)app;
	/* Import any service entries the producer has not persisted yet. */
	stored = fplinux_sms_store_sync(NULL, FPLINUX_SMS_SERVICE_PATH);
	if (stored < 0 && errno != ENOENT)
		perror("fplinux-messages: sync");
}

static void load_contacts(struct messages_app *app)
{
	if (app->contacts_loaded)
		return;
	app->contacts_loaded = true;
	if (!fplinux_contact_list_load(NULL, &app->contacts))
		perror("fplinux-messages: contacts");
}

static void populate_list(struct messages_app *app)
{
	if (!app->list)
		return;
	fplinux_ui_list_delete_all(app->list);
	if (!app->thread_count) {
		fplinux_ui_list_append(app->list, _("No messages"), NULL);
		return;
	}
	for (size_t i = 0; i < app->thread_count; i++) {
		const struct sms_thread *thread = &app->threads[i];
		const struct fplinux_sms_record *latest =
			&app->records.items[thread->records[thread->count - 1]];
		const char *title = thread_title(app, thread, NULL);
		const char *detail = latest->text[0] ? latest->text : NULL;
		size_t row = fplinux_ui_list_append(app->list, title, detail);

		if (row != SIZE_MAX)
			fplinux_ui_list_set_emphasis(
				app->list, row, thread_has_unread(app,
								  thread));
	}
}

static void populate_thread_list(struct messages_app *app)
{
	const struct sms_thread *thread;
	size_t count;

	if (!app->thread_list || app->current_thread >= app->thread_count)
		return;
	thread = &app->threads[app->current_thread];
	count = thread->count;
	fplinux_ui_list_delete_all(app->thread_list);
	for (size_t row = 0; row < count; row++) {
		/* Newest message first. */
		size_t record_index = thread->records[count - 1 - row];
		const struct fplinux_sms_record *record =
			&app->records.items[record_index];
		const char *text = record->text[0] ? record->text :
						      _("No text");
		const char *label = record_state_label(record);
		char date_buffer[FPLINUX_SMS_TIMESTAMP_BYTES];
		const char *when = record_date(record, date_buffer,
					       sizeof(date_buffer));
		char detail[128];
		size_t row_index;

		if (when)
			snprintf(detail, sizeof(detail), "%s  %s", label,
				 when);
		else
			snprintf(detail, sizeof(detail), "%s", label);
		row_index =
			fplinux_ui_list_append(app->thread_list, text, detail);
		if (row_index != SIZE_MAX)
			fplinux_ui_list_set_emphasis(
				app->thread_list, row_index,
				record->direction == FPLINUX_SMS_INBOUND &&
					!record->read);
	}
}

static void reload_from_storage(struct messages_app *app)
{
	char thread_address[FPLINUX_SMS_ADDRESS_BYTES] = "";
	bool in_thread = app->thread_list &&
			 app->current_thread < app->thread_count;

	if (in_thread)
		snprintf(thread_address, sizeof(thread_address), "%s",
			 app->threads[app->current_thread].address);
	sync_messages(app);
	load_messages(app);
	if (in_thread) {
		size_t index = find_thread(app, thread_address);

		if (index < app->thread_count) {
			app->current_thread = index;
			if (app->thread_list)
				populate_thread_list(app);
		} else {
			struct fplinux_ui_screen *screen = app->thread_list;

			app->current_thread = 0;
			if (screen &&
			    fplinux_ui_current(app->ui) == screen) {
				app->thread_list = NULL;
				fplinux_ui_go_back(app->ui);
			} else if (screen) {
				app->thread_list = NULL;
			}
		}
	}
	if (app->list)
		populate_list(app);
}

static void watch_inbox_directory(struct messages_app *app)
{
	if (app->inbox_fd < 0 || app->inbox_wd >= 0)
		return;
	app->inbox_wd = inotify_add_watch(
		app->inbox_fd, "/run/fplinux-sms",
		IN_CREATE | IN_CLOSE_WRITE | IN_MOVED_TO);
	if (app->inbox_wd >= 0 && app->run_wd >= 0) {
		inotify_rm_watch(app->inbox_fd, app->run_wd);
		app->run_wd = -1;
	}
}

static void inbox_changed(struct fplinux_ui *ui, int fd, short events,
			  void *context)
{
	struct messages_app *app = context;
	char buffer[4096];
	bool reload = false;

	(void)ui;
	if (!(events & POLLIN))
		return;
	if (app->inbox_fd != fd)
		return;
	for (;;) {
		ssize_t count = read(fd, buffer, sizeof(buffer));

		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			break;
		for (char *p = buffer; p < buffer + count;) {
			struct inotify_event *event = (struct inotify_event *)p;

			if (event->wd == app->inbox_wd) {
				if (!event->len || !event->name[0] ||
				    !strcmp(event->name, "inbox"))
					reload = true;
			} else if (event->wd == app->run_wd && event->len &&
				   !strcmp(event->name, "fplinux-sms")) {
				watch_inbox_directory(app);
				reload = true;
			}
			p += sizeof(*event) + event->len;
		}
	}
	if (reload)
		reload_from_storage(app);
}

static void update_read_emphasis(struct messages_app *app)
{
	if (app->list && app->thread_count &&
	    fplinux_ui_list_size(app->list) == app->thread_count) {
		for (size_t i = 0; i < app->thread_count; i++) {
			fplinux_ui_list_set_emphasis(
				app->list, i,
				thread_has_unread(app, &app->threads[i]));
		}
	}
	if (app->thread_list &&
	    app->current_thread < app->thread_count) {
		const struct sms_thread *thread =
			&app->threads[app->current_thread];

		if (fplinux_ui_list_size(app->thread_list) != thread->count)
			return;
		for (size_t row = 0; row < thread->count; row++) {
			size_t record_index =
				thread->records[thread->count - 1 - row];
			const struct fplinux_sms_record *record =
				&app->records.items[record_index];

			fplinux_ui_list_set_emphasis(
				app->thread_list, row,
				record->direction == FPLINUX_SMS_INBOUND &&
					!record->read);
		}
	}
}

static void show_error(struct messages_app *app, const char *title,
		       const char *text)
{
	struct fplinux_ui_screen *alert = fplinux_ui_alert_new(
		app->ui, FPLINUX_UI_ALERT_ERROR, title, text, 0);

	if (alert)
		fplinux_ui_push(app->ui, alert);
}

static void update_record_state(const char *id, enum fplinux_sms_state state)
{
	struct fplinux_sms_record_list store;

	fplinux_sms_record_list_init(&store);
	if (!fplinux_sms_store_load(NULL, &store))
		return;
	for (size_t i = 0; i < store.count; i++) {
		if (strcmp(store.items[i].id, id) != 0)
			continue;
		store.items[i].state = state;
		if (!fplinux_sms_record_save(NULL, &store.items[i]))
			perror("fplinux-messages: save state");
		break;
	}
	fplinux_sms_record_list_free(&store);
}

static void send_cleanup(struct messages_app *app)
{
	if (app->send_fd >= 0) {
		if (app->ui)
			fplinux_ui_unwatch_fd(app->ui, app->send_fd);
		close(app->send_fd);
		app->send_fd = -1;
	}
	if (app->send_timer_fd >= 0) {
		if (app->ui)
			fplinux_ui_unwatch_fd(app->ui, app->send_timer_fd);
		close(app->send_timer_fd);
		app->send_timer_fd = -1;
	}
	app->send_state = SEND_NONE;
	app->send_out_len = 0;
	app->send_out_sent = 0;
	app->send_in_len = 0;
}

static void send_io(struct fplinux_ui *ui, int fd, short events,
		    void *context);

static void send_refresh_watch(struct messages_app *app)
{
	short events;

	if (app->send_fd < 0)
		return;
	if (app->send_state == SEND_CONNECTING)
		events = POLLOUT;
	else if (app->send_out_sent < app->send_out_len)
		events = POLLIN | POLLOUT;
	else
		events = POLLIN;
	(void)fplinux_ui_watch_fd(app->ui, app->send_fd, events, send_io,
				  app);
}

static void send_finish(struct messages_app *app, bool ok,
			const char *reason)
{
	char record_id[FPLINUX_SMS_ID_BYTES];

	snprintf(record_id, sizeof(record_id), "%s", app->send_record_id);
	send_cleanup(app);
	if (record_id[0])
		update_record_state(record_id,
				    ok ? FPLINUX_SMS_SENT : FPLINUX_SMS_FAILED);
	app->send_record_id[0] = '\0';
	if (app->send_alert) {
		struct fplinux_ui_screen *alert = app->send_alert;

		app->send_alert = NULL;
		if (fplinux_ui_current(app->ui) == alert)
			fplinux_ui_pop(app->ui);
	}
	if (ok) {
		if (app->compose_screen) {
			struct fplinux_ui_screen *compose =
				app->compose_screen;

			app->compose_screen = NULL;
			if (fplinux_ui_current(app->ui) == compose)
				fplinux_ui_pop(app->ui);
		}
		if (app->reply_from_view && app->view_screen) {
			struct fplinux_ui_screen *view = app->view_screen;

			app->view_screen = NULL;
			app->view_record_id[0] = '\0';
			app->view_address[0] = '\0';
			if (fplinux_ui_current(app->ui) == view)
				fplinux_ui_pop(app->ui);
		}
		app->reply_from_view = false;
		reload_from_storage(app);
	} else {
		reload_from_storage(app);
		if (reason)
			show_error(app, _("Not sent"), reason);
	}
}

static void send_flush(struct messages_app *app)
{
	while (app->send_out_sent < app->send_out_len) {
		ssize_t count;

		if (app->send_fd < 0 ||
		    app->send_state == SEND_CONNECTING)
			return;
		count = send(app->send_fd,
			     app->send_out + app->send_out_sent,
			     app->send_out_len - app->send_out_sent,
			     MSG_NOSIGNAL);
		if (count < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return;
			send_finish(app, false,
				    _("Could not send message."));
			return;
		}
		if (!count) {
			send_finish(app, false,
				    _("Could not send message."));
			return;
		}
		app->send_out_sent += (size_t)count;
	}
}

/* Returns true when the exchange finished or changed state past flushing. */
static bool send_process_input(struct messages_app *app)
{
	if (app->send_state == SEND_PROMPT) {
		char *prompt = strstr(app->send_in, "> ");

		if (prompt) {
			size_t length = app->send_pdu_len;

			if (length + 3 > sizeof(app->send_out)) {
				send_finish(app, false,
					    _("Could not send message."));
				return true;
			}
			memcpy(app->send_out, app->send_pdu, length);
			app->send_out[length++] = 0x1a;
			app->send_out[length++] = '\r';
			app->send_out[length++] = '\n';
			app->send_out_len = length;
			app->send_out_sent = 0;
			app->send_in_len = 0;
			app->send_in[0] = '\0';
			app->send_state = SEND_RESULT;
			send_flush(app);
			return app->send_state == SEND_NONE;
		}
		if (app->send_in_len > 1024) {
			char last = app->send_in[app->send_in_len - 1];

			app->send_in_len = 0;
			if (last == '>')
				app->send_in[app->send_in_len++] = last;
			app->send_in[app->send_in_len] = '\0';
		}
		return false;
	}
	if (app->send_state == SEND_RESULT) {
		for (;;) {
			char *newline = memchr(app->send_in, '\n',
					       app->send_in_len);
			size_t line_length;
			size_t consumed;
			size_t copy;
			char line[160];
			char *start;
			char *end;

			if (!newline)
				return false;
			line_length = (size_t)(newline - app->send_in);
			consumed = line_length + 1;
			copy = line_length;
			if (copy >= sizeof(line))
				copy = sizeof(line) - 1;
			memcpy(line, app->send_in, copy);
			line[copy] = '\0';
			memmove(app->send_in, newline + 1,
				app->send_in_len - consumed);
			app->send_in_len -= consumed;
			app->send_in[app->send_in_len] = '\0';
			start = line;
			while (*start == ' ' || *start == '\t')
				start++;
			end = start + strlen(start);
			while (end > start &&
			       (end[-1] == '\r' || end[-1] == ' ' ||
				end[-1] == '\t'))
				*--end = '\0';
			if (!strcmp(start, "OK")) {
				send_finish(app, true, NULL);
				return true;
			}
			if (!strncmp(start, "ERROR", 5) ||
			    !strncmp(start, "+CMS ERROR:", 11) ||
			    !strncmp(start, "+CME ERROR:", 11)) {
				send_finish(app, false,
					    _("Could not send message."));
				return true;
			}
		}
	}
	return false;
}

static void send_read_available(struct messages_app *app)
{
	for (;;) {
		ssize_t count;

		if (app->send_in_len + 1 >= sizeof(app->send_in)) {
			send_finish(app, false,
				    _("Could not send message."));
			return;
		}
		count = read(app->send_fd,
			     app->send_in + app->send_in_len,
			     sizeof(app->send_in) - app->send_in_len - 1);
		if (count > 0) {
			app->send_in_len += (size_t)count;
			app->send_in[app->send_in_len] = '\0';
			if (send_process_input(app))
				return;
			continue;
		}
		if (!count) {
			send_finish(app, false,
				    _("Could not send message."));
			return;
		}
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return;
		send_finish(app, false, _("Could not send message."));
		return;
	}
}

static void send_io(struct fplinux_ui *ui, int fd, short events,
		    void *context)
{
	struct messages_app *app = context;

	(void)ui;
	if (fd != app->send_fd || app->send_state == SEND_NONE)
		return;
	if (app->send_state == SEND_CONNECTING) {
		int error = 0;
		socklen_t error_length = sizeof(error);

		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error,
			       &error_length) != 0)
			error = errno;
		if (error) {
			send_finish(app, false,
				    _("Could not send message."));
			return;
		}
		app->send_state = SEND_PROMPT;
		send_flush(app);
		if (app->send_state == SEND_NONE)
			return;
	}
	if (events & POLLOUT) {
		send_flush(app);
		if (app->send_state == SEND_NONE)
			return;
	}
	if (events & (POLLIN | POLLHUP | POLLERR))
		send_read_available(app);
	if (app->send_state != SEND_NONE)
		send_refresh_watch(app);
}

static void send_timeout_io(struct fplinux_ui *ui, int fd, short events,
			    void *context)
{
	struct messages_app *app = context;
	uint64_t expirations;

	(void)ui;
	if (fd != app->send_timer_fd || !(events & POLLIN))
		return;
	if (read(fd, &expirations, sizeof(expirations)) < 0) {
		/* The timeout still fires. */
	}
	if (app->send_state != SEND_NONE)
		send_finish(app, false, _("Could not send message."));
}

static bool start_send(struct messages_app *app, const char *record_id,
		       const char *pdu, size_t cmgs_length)
{
	struct sockaddr_in address;
	struct itimerspec timeout = {
		.it_value = { .tv_sec = SMS_SEND_TIMEOUT_SECONDS },
	};
	int written;
	int timer_fd;

	if (strlen(pdu) >= sizeof(app->send_pdu))
		return false;
	app->send_fd = -1;
	app->send_timer_fd = -1;
	app->send_state = SEND_NONE;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_port = htons(SMS_SEND_PORT);
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	app->send_fd = socket(AF_INET,
			      SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (app->send_fd < 0)
		return false;
	written = snprintf(app->send_out, sizeof(app->send_out),
			   "AT+CMGS=%zu\r\n", cmgs_length);
	if (written < 0 || (size_t)written >= sizeof(app->send_out)) {
		close(app->send_fd);
		app->send_fd = -1;
		return false;
	}
	app->send_out_len = (size_t)written;
	app->send_out_sent = 0;
	app->send_in_len = 0;
	snprintf(app->send_record_id, sizeof(app->send_record_id), "%s",
		 record_id);
	snprintf(app->send_pdu, sizeof(app->send_pdu), "%s", pdu);
	app->send_pdu_len = strlen(app->send_pdu);
	if (connect(app->send_fd, (struct sockaddr *)&address,
		    sizeof(address)) == 0) {
		app->send_state = SEND_PROMPT;
	} else if (errno == EINPROGRESS) {
		app->send_state = SEND_CONNECTING;
	} else {
		close(app->send_fd);
		app->send_fd = -1;
		return false;
	}
	if (!fplinux_ui_watch_fd(
		    app->ui, app->send_fd,
		    app->send_state == SEND_CONNECTING ? POLLOUT :
							 POLLIN | POLLOUT,
		    send_io, app)) {
		send_cleanup(app);
		return false;
	}
	timer_fd = timerfd_create(CLOCK_MONOTONIC,
				  TFD_NONBLOCK | TFD_CLOEXEC);
	if (timer_fd >= 0) {
		if (timerfd_settime(timer_fd, 0, &timeout, NULL) == 0 &&
		    fplinux_ui_watch_fd(app->ui, timer_fd, POLLIN,
					send_timeout_io, app)) {
			app->send_timer_fd = timer_fd;
		} else {
			close(timer_fd);
		}
	}
	{
		struct fplinux_ui_screen *alert = fplinux_ui_alert_new(
			app->ui, FPLINUX_UI_ALERT_INFO, _("Sending"),
			_("Sending message"), 0);

		if (alert) {
			fplinux_ui_alert_set_progress(alert, 0, 0);
			app->send_alert = alert;
			fplinux_ui_push(app->ui, alert);
		}
	}
	return true;
}

static bool delete_record(struct messages_app *app, const char *id)
{
	for (size_t i = 0; i < app->records.count; i++) {
		if (strcmp(app->records.items[i].id, id) != 0)
			continue;
		app->records.items[i].deleted = true;
		return fplinux_sms_record_save(NULL, &app->records.items[i]);
	}
	return false;
}

static void delete_command(struct fplinux_ui *ui,
			   struct fplinux_ui_screen *screen, int id,
			   void *context)
{
	struct messages_app *app = context;

	(void)screen;
	if (id != CMD_CONFIRM_DELETE)
		return;
	if (app->view_record_id[0] &&
	    !delete_record(app, app->view_record_id))
		perror("fplinux-messages: delete");
	app->view_record_id[0] = '\0';
	app->view_address[0] = '\0';
	if (app->view_screen) {
		struct fplinux_ui_screen *view = app->view_screen;

		app->view_screen = NULL;
		if (fplinux_ui_current(ui) == view)
			fplinux_ui_pop(ui);
	}
	reload_from_storage(app);
}

static void ask_delete(struct messages_app *app)
{
	const struct fplinux_ui_command confirm = {
		.id = CMD_CONFIRM_DELETE,
		.type = FPLINUX_UI_COMMAND_OK,
		.label = _("Delete"),
		.icon = fplinux_ui_glyph(app->ui, "delete",
					 FPLINUX_UI_GLYPH_ROW),
	};
	const struct fplinux_ui_command cancel = {
		.id = CMD_CANCEL_DELETE,
		.type = FPLINUX_UI_COMMAND_CANCEL,
		.label = _("Cancel"),
		.icon = fplinux_ui_glyph(app->ui, "cancel",
					 FPLINUX_UI_GLYPH_ROW),
	};
	struct fplinux_ui_screen *alert = fplinux_ui_alert_new(
		app->ui, FPLINUX_UI_ALERT_CONFIRMATION, _("Delete message"),
		_("Delete this message?"), 0);

	if (!alert)
		return;
	fplinux_ui_screen_add_command(alert, &confirm);
	fplinux_ui_screen_add_command(alert, &cancel);
	fplinux_ui_screen_set_listener(alert, delete_command, NULL, app);
	fplinux_ui_push(app->ui, alert);
}

static void send_reply(struct messages_app *app)
{
	struct fplinux_ui_screen *screen = app->compose_screen;
	const char *to;
	const char *text;
	char normalized[FPLINUX_SMS_ADDRESS_BYTES];
	char pdu[400];
	char state_id[FPLINUX_SMS_ID_BYTES];
	size_t cmgs_length = 0;
	struct fplinux_sms_record record;

	if (!screen)
		return;
	to = fplinux_ui_form_get_text(screen, app->compose_to_item);
	text = fplinux_ui_form_get_text(screen, app->compose_text_item);
	if (!to)
		to = "";
	if (!text)
		text = "";
	if (!text[0]) {
		show_error(app, _("Not sent"), _("Enter a message."));
		return;
	}
	if (!fplinux_sms_normalize_address(to, normalized,
					   sizeof(normalized))) {
		show_error(app, _("Not sent"), _("Enter a phone number."));
		return;
	}
	if (!fplinux_sms_encode_submit_pdu(normalized, text, pdu, sizeof(pdu),
					   &cmgs_length)) {
		show_error(app, _("Not sent"),
			   errno == EOVERFLOW ? _("Message too long.") :
						_("Enter a phone number."));
		return;
	}
	memset(&record, 0, sizeof(record));
	snprintf(record.address, sizeof(record.address), "%s", normalized);
	snprintf(record.text, sizeof(record.text), "%s", text);
	record.direction = FPLINUX_SMS_OUTBOUND;
	record.state = FPLINUX_SMS_PENDING;
	record.read = true;
	record.cp_status = -1;
	/* Keep timestamp empty to match the CP's SMS-SUBMIT record later;
	 * the generated id carries the local creation time for ordering. */
	if (!fplinux_sms_record_save(NULL, &record)) {
		show_error(app, _("Not sent"), _("Could not save message."));
		return;
	}
	snprintf(state_id, sizeof(state_id), "%s", record.id);
	if (!start_send(app, record.id, pdu, cmgs_length)) {
		update_record_state(state_id, FPLINUX_SMS_FAILED);
		reload_from_storage(app);
		show_error(app, _("Not sent"),
			   _("Could not reach the modem."));
	}
}

static void compose_command(struct fplinux_ui *ui,
			    struct fplinux_ui_screen *screen, int id,
			    void *context);

static void show_compose(struct messages_app *app, const char *address,
			 bool from_view)
{
	struct fplinux_ui_screen *screen;
	enum fplinux_ui_text_constraint constraint;
	char normalized[FPLINUX_CONTACTS_NUMBER_BYTES];

	if (!address)
		address = "";
	fplinux_contacts_normalize_number(address, normalized,
					  sizeof(normalized));
	constraint = normalized[0] ? FPLINUX_UI_TEXT_PHONE :
				     FPLINUX_UI_TEXT_ANY;
	screen = fplinux_ui_form_new(app->ui, _("Reply"));
	if (!screen)
		return;
	app->compose_to_item = fplinux_ui_form_append_text_field(
		screen, _("To"), address, FPLINUX_SMS_ADDRESS_BYTES - 1,
		constraint);
	app->compose_text_item = fplinux_ui_form_append_text_field(
		screen, _("Message"), "", 160, FPLINUX_UI_TEXT_ANY);
	app->compose_screen = screen;
	app->reply_from_view = from_view;
	fplinux_ui_form_set_focus(screen, app->compose_text_item);
	screen_add_cmd(app, screen, CMD_SEND, FPLINUX_UI_COMMAND_OK,
		       _("Send"), "send", 0);
	screen_add_cmd(app, screen, CMD_BACK, FPLINUX_UI_COMMAND_CANCEL,
		       _("Cancel"), "cancel", 1);
	fplinux_ui_screen_set_listener(screen, compose_command, NULL, app);
	fplinux_ui_push(app->ui, screen);
}

static void compose_command(struct fplinux_ui *ui,
			    struct fplinux_ui_screen *screen, int id,
			    void *context)
{
	struct messages_app *app = context;

	if (id == CMD_BACK) {
		if (app->compose_screen == screen)
			app->compose_screen = NULL;
		app->reply_from_view = false;
		fplinux_ui_go_back(ui);
	} else if (id == CMD_SEND) {
		send_reply(app);
	}
}

static void view_command(struct fplinux_ui *ui,
			 struct fplinux_ui_screen *screen, int id,
			 void *context)
{
	struct messages_app *app = context;

	if (id == CMD_BACK) {
		if (app->view_screen == screen)
			app->view_screen = NULL;
		app->view_record_id[0] = '\0';
		app->view_address[0] = '\0';
		fplinux_ui_go_back(ui);
	} else if (id == CMD_REPLY) {
		show_compose(app, app->view_address, true);
	} else if (id == CMD_DELETE) {
		ask_delete(app);
	}
}

static void show_view(struct messages_app *app, size_t index)
{
	struct fplinux_sms_record *record;
	const struct fplinux_contact *contact = NULL;
	const char *title;
	struct fplinux_ui_screen *view;
	const char *peer_label;
	char date_buffer[FPLINUX_SMS_TIMESTAMP_BYTES];
	const char *date;

	if (index >= app->records.count)
		return;
	record = &app->records.items[index];
	load_contacts(app);
	title = record_title(app, record, &contact);
	view = fplinux_ui_form_new(app->ui, _("Message"));
	if (!view)
		return;
	app->view_screen = view;
	snprintf(app->view_record_id, sizeof(app->view_record_id), "%s",
		 record->id);
	snprintf(app->view_address, sizeof(app->view_address), "%s",
		 record->address);
	peer_label = record->direction == FPLINUX_SMS_OUTBOUND ? _("To") :
							       _("From");
	fplinux_ui_form_append_string(view, peer_label, title);
	if (contact && contact->fn[0] &&
	    strcmp(contact->fn, record->address) != 0)
		fplinux_ui_form_append_string(view, _("Number"),
					      record->address);
	date = record_date(record, date_buffer, sizeof(date_buffer));
	fplinux_ui_form_append_string(view, _("Date"),
				      date ? date : _("Unknown"));
	fplinux_ui_form_append_string(view, _("Message"), record->text);
	if (record->direction == FPLINUX_SMS_INBOUND && !record->read) {
		record->read = true;
		if (!fplinux_sms_record_save(NULL, record))
			perror("fplinux-messages: mark read");
		update_read_emphasis(app);
	}
	screen_add_cmd(app, view, CMD_REPLY, FPLINUX_UI_COMMAND_SCREEN,
		       _("Reply"), "edit", 0);
	screen_add_cmd(app, view, CMD_DELETE, FPLINUX_UI_COMMAND_SCREEN,
		       _("Delete"), "delete", 1);
	screen_add_cmd(app, view, CMD_BACK, FPLINUX_UI_COMMAND_BACK, NULL,
		       "back", 10);
	fplinux_ui_screen_set_listener(view, view_command, NULL, app);
	fplinux_ui_push(app->ui, view);
}

static void thread_command(struct fplinux_ui *ui,
			   struct fplinux_ui_screen *screen, int id,
			   void *context);

static void show_thread(struct messages_app *app, size_t thread_index)
{
	const struct sms_thread *thread;
	struct fplinux_ui_screen *screen;

	if (thread_index >= app->thread_count)
		return;
	load_contacts(app);
	thread = &app->threads[thread_index];
	screen = fplinux_ui_list_new(app->ui, thread_title(app, thread, NULL),
				     FPLINUX_UI_LIST_IMPLICIT);
	if (!screen)
		return;
	app->thread_list = screen;
	app->current_thread = thread_index;
	screen_add_cmd(app, screen, CMD_REPLY, FPLINUX_UI_COMMAND_SCREEN,
		       _("Reply"), "edit", 0);
	screen_add_cmd(app, screen, CMD_BACK, FPLINUX_UI_COMMAND_BACK, NULL,
		       "back", 10);
	fplinux_ui_screen_set_listener(screen, thread_command, NULL, app);
	populate_thread_list(app);
	fplinux_ui_push(app->ui, screen);
}

static void thread_command(struct fplinux_ui *ui,
			   struct fplinux_ui_screen *screen, int id,
			   void *context)
{
	struct messages_app *app = context;
	const struct sms_thread *thread;
	size_t count;
	size_t row;

	(void)screen;
	if (id == CMD_BACK) {
		app->thread_list = NULL;
		app->current_thread = 0;
		populate_list(app);
		fplinux_ui_go_back(ui);
		return;
	}
	if (id == CMD_REPLY) {
		if (app->current_thread < app->thread_count)
			show_compose(
				app,
				app->threads[app->current_thread].address,
				false);
		return;
	}
	if (id != FPLINUX_UI_SELECT_COMMAND ||
	    app->current_thread >= app->thread_count || !app->thread_list)
		return;
	thread = &app->threads[app->current_thread];
	count = thread->count;
	row = fplinux_ui_list_get_focused(app->thread_list);
	if (row < count)
		show_view(app, thread->records[count - 1 - row]);
}

static void list_command(struct fplinux_ui *ui,
			 struct fplinux_ui_screen *screen, int id,
			 void *context)
{
	struct messages_app *app = context;

	(void)screen;
	if (id == CMD_BACK) {
		fplinux_ui_go_back(ui);
	} else if (id == CMD_REFRESH) {
		sync_messages(app);
		load_messages(app);
		populate_list(app);
	} else if (id == FPLINUX_UI_SELECT_COMMAND) {
		size_t index;

		if (!app->thread_count)
			return;
		index = fplinux_ui_list_get_focused(app->list);
		if (index < app->thread_count)
			show_thread(app, index);
	}
}

static void show_list(struct messages_app *app)
{
	if (!app->list) {
		app->list = fplinux_ui_list_new(
			app->ui, _("Messages"), FPLINUX_UI_LIST_IMPLICIT);
		if (!app->list)
			return;
		screen_add_cmd(app, app->list, CMD_REFRESH,
			       FPLINUX_UI_COMMAND_SCREEN, _("Refresh"),
			       "refresh", 5);
		screen_add_cmd(app, app->list, CMD_BACK,
			       FPLINUX_UI_COMMAND_BACK, NULL, "back", 10);
		fplinux_ui_screen_set_listener(app->list, list_command, NULL,
					       app);
		fplinux_ui_push(app->ui, app->list);
	}
	load_messages(app);
	populate_list(app);
}

static void app_event(struct fplinux_ui *ui,
		      const struct fplinux_ui_event *event, void *context)
{
	struct messages_app *app = context;

	(void)ui;
	if (event->type == FPLINUX_UI_EVENT_ACTIVATION &&
	    event->activation == FPLINUX_UI_ACTIVATION_OPEN) {
		/* Cold start already rendered the list once; avoid a second
		 * storage/contact scan before the app has settled. */
		if (!app->activation_seen) {
			app->activation_seen = true;
			return;
		}
		reload_from_storage(app);
	}
}

int main(int argc, char **argv)
{
	struct fplinux_cli cli = {
		.program = "fplinux-messages",
		.description = "Read incoming SMS messages",
	};
	struct messages_app app = {
		.inbox_fd = -1,
		.inbox_wd = -1,
		.run_wd = -1,
		.send_fd = -1,
		.send_timer_fd = -1,
	};
	int result;

	result = fplinux_cli_parse(&cli, argc, argv);
	if (result != FPLINUX_CLI_READY)
		return result;
	fplinux_sms_record_list_init(&app.records);
	fplinux_contact_list_init(&app.contacts);
	app.ui = fplinux_ui_open(APP_ID, app_event, &app);
	if (!app.ui) {
		perror("fplinux-messages: open UI");
		return 1;
	}
	app.inbox_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (app.inbox_fd >= 0) {
		watch_inbox_directory(&app);
		if (app.inbox_wd < 0 && app.run_wd < 0 &&
		    (app.run_wd = inotify_add_watch(
			     app.inbox_fd, "/run", IN_CREATE | IN_MOVED_TO)) < 0)
			perror("fplinux-messages: watch /run");
		if ((app.inbox_wd >= 0 || app.run_wd >= 0) &&
		    fplinux_ui_watch_fd(app.ui, app.inbox_fd, POLLIN,
					inbox_changed, &app))
			app.inbox_watched = true;
	}
	show_list(&app);
	if (!app.list) {
		perror("fplinux-messages: list");
		if (app.inbox_watched)
			fplinux_ui_unwatch_fd(app.ui, app.inbox_fd);
		if (app.inbox_fd >= 0)
			close(app.inbox_fd);
		fplinux_ui_close(app.ui);
		return 1;
	}
	result = fplinux_ui_run(app.ui);
	send_cleanup(&app);
	if (app.inbox_watched)
		fplinux_ui_unwatch_fd(app.ui, app.inbox_fd);
	if (app.inbox_fd >= 0)
		close(app.inbox_fd);
	fplinux_ui_close(app.ui);
	clear_threads(&app);
	fplinux_sms_record_list_free(&app.records);
	fplinux_contact_list_free(&app.contacts);
	return result < 0 ? 1 : 0;
}
