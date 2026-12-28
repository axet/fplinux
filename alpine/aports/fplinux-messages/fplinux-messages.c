/* SPDX-License-Identifier: GPL-2.0-only */
#define _POSIX_C_SOURCE 200809L
#include "fplinux-cli.h"
#include "fplinux-contacts.h"
#include "fplinux-sms.h"

#include <fplinux/fplinux-ui.h>
#include <fplinux/fplinux-ui-screen.h>

#include <errno.h>
#include <libintl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP_ID "org.fplinux.messages"
#define _(text) gettext(text)

enum command {
	CMD_REFRESH = 1,
	CMD_BACK,
};

struct messages_app {
	struct fplinux_ui *ui;
	struct fplinux_ui_screen *list;
	struct fplinux_sms_record_list records;
	struct fplinux_contact_list contacts;
	bool contacts_loaded;
	bool activation_seen;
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

static void load_messages(struct messages_app *app)
{
	if (!fplinux_sms_load_merged(NULL, FPLINUX_SMS_SERVICE_PATH,
				     &app->records))
		perror("fplinux-messages: load");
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
	if (!app->records.count) {
		fplinux_ui_list_append(app->list, _("No messages"), NULL);
		return;
	}
	for (size_t i = 0; i < app->records.count; i++) {
		const struct fplinux_sms_record *record =
			&app->records.items[i];
		const char *title = record_title(app, record, NULL);
		const char *detail = record->text[0] ? record->text : NULL;

		fplinux_ui_list_append(app->list, title, detail);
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
	}
	screen_add_cmd(app, view, CMD_BACK, FPLINUX_UI_COMMAND_BACK, NULL,
		       "back", 10);
	fplinux_ui_screen_set_listener(view, view_command, NULL, app);
	fplinux_ui_push(app->ui, view);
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

		if (!app->records.count)
			return;
		index = fplinux_ui_list_get_focused(app->list);
		if (index < app->records.count)
			show_view(app, index);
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
		/* Cold start already populated the list before the first frame;
		 * do not scan shared storage and contacts a second time. */
		if (!app->activation_seen) {
			app->activation_seen = true;
			return;
		}
		load_messages(app);
		populate_list(app);
	}
}

int main(int argc, char **argv)
{
	struct fplinux_cli cli = {
		.program = "fplinux-messages",
		.description = "Read incoming SMS messages",
	};
	struct messages_app app = { 0 };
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
	show_list(&app);
	if (!app.list) {
		perror("fplinux-messages: list");
		fplinux_ui_close(app.ui);
		return 1;
	}
	result = fplinux_ui_run(app.ui);
	fplinux_ui_close(app.ui);
	fplinux_sms_record_list_free(&app.records);
	fplinux_contact_list_free(&app.contacts);
	return result < 0 ? 1 : 0;
}
