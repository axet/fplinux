/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "fplinux-cli.h"
#include "fplinux-contacts.h"
#include "fplinux-sms.h"

#include <fplinux/fplinux-ui.h>
#include <fplinux/fplinux-ui-screen.h>

#include <errno.h>
#include <libintl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

#define APP_ID "org.fplinux.messages"
#define _(text) gettext(text)

enum command {
	CMD_REFRESH = 1,
	CMD_BACK,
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
	int result = strcmp(a->timestamp, b->timestamp);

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
		const char *label =
			record->direction == FPLINUX_SMS_OUTBOUND ?
				_("Sent") : _("Received");
		char detail[96];
		size_t row_index;

		if (record->timestamp[0])
			snprintf(detail, sizeof(detail), "%s  %s", label,
				 record->timestamp);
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

		if (index < app->thread_count)
			app->current_thread = index;
		else
			app->current_thread = 0;
		if (app->thread_list)
			populate_thread_list(app);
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

static void view_command(struct fplinux_ui *ui,
			 struct fplinux_ui_screen *screen, int id,
			 void *context)
{
	(void)screen;
	(void)context;
	if (id == CMD_BACK)
		fplinux_ui_go_back(ui);
}

static void show_view(struct messages_app *app, size_t index)
{
	struct fplinux_sms_record *record;
	const struct fplinux_contact *contact = NULL;
	const char *title;
	struct fplinux_ui_screen *view;
	const char *peer_label;

	if (index >= app->records.count)
		return;
	record = &app->records.items[index];
	load_contacts(app);
	title = record_title(app, record, &contact);
	view = fplinux_ui_form_new(app->ui, _("Message"));
	if (!view)
		return;
	peer_label = record->direction == FPLINUX_SMS_OUTBOUND ? _("To") :
							       _("From");
	fplinux_ui_form_append_string(view, peer_label, title);
	if (contact && contact->fn[0] &&
	    strcmp(contact->fn, record->address) != 0)
		fplinux_ui_form_append_string(view, _("Number"),
					      record->address);
	fplinux_ui_form_append_string(view, _("Date"),
				      record->timestamp[0] ? record->timestamp :
							     _("Unknown"));
	fplinux_ui_form_append_string(view, _("Message"), record->text);
	if (record->direction == FPLINUX_SMS_INBOUND && !record->read) {
		record->read = true;
		if (!fplinux_sms_record_save(NULL, record))
			perror("fplinux-messages: mark read");
		update_read_emphasis(app);
	}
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
