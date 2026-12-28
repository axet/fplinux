/* SPDX-License-Identifier: GPL-2.0-only */
#define _POSIX_C_SOURCE 200809L
#include "fplinux-cli.h"
#include "fplinux-sms.h"

#include <fplinux/fplinux-ui.h>
#include <fplinux/fplinux-ui-screen.h>

#include <errno.h>
#include <fcntl.h>
#include <libintl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define APP_ID "org.fplinux.messages"
#define INBOX_READ_BYTES 131072U
#define _(text) gettext(text)

enum command {
	CMD_REFRESH = 1,
	CMD_BACK,
};

struct messages_app {
	struct fplinux_ui *ui;
	struct fplinux_ui_screen *list;
	struct fplinux_sms_inbox inbox;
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

static void load_inbox(struct messages_app *app)
{
	char *data;
	size_t used = 0;
	int fd;

	app->inbox.count = 0;
	fd = open(FPLINUX_SMS_INBOX_PATH, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		if (errno != ENOENT)
			perror("fplinux-messages: inbox");
		return;
	}
	data = malloc(INBOX_READ_BYTES);
	if (!data) {
		close(fd);
		return;
	}
	while (used < INBOX_READ_BYTES) {
		ssize_t count = read(fd, data + used, INBOX_READ_BYTES - used);

		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			break;
		used += (size_t)count;
	}
	close(fd);
	if (used && !fplinux_sms_inbox_parse(data, used, &app->inbox))
		fputs("fplinux-messages: malformed inbox\n", stderr);
	free(data);
}

static void populate_list(struct messages_app *app)
{
	if (!app->list)
		return;
	fplinux_ui_list_delete_all(app->list);
	if (!app->inbox.count) {
		fplinux_ui_list_append(app->list, _("No messages"), NULL);
		return;
	}
	for (size_t i = 0; i < app->inbox.count; i++) {
		const struct fplinux_sms_message *m =
			&app->inbox.messages[i];
		const char *from = m->address[0] ? m->address : _("Unknown");

		fplinux_ui_list_append(app->list, from,
				       m->text[0] ? m->text : NULL);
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
	const struct fplinux_sms_message *m;
	struct fplinux_ui_screen *view;

	if (index >= app->inbox.count)
		return;
	m = &app->inbox.messages[index];
	view = fplinux_ui_form_new(app->ui, _("Message"));
	if (!view)
		return;
	fplinux_ui_form_append_string(view, _("From"),
				      m->address[0] ? m->address :
						      _("Unknown"));
	fplinux_ui_form_append_string(view, _("Date"), m->timestamp);
	fplinux_ui_form_append_string(view, _("Message"), m->text);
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
		load_inbox(app);
		populate_list(app);
	} else if (id == FPLINUX_UI_SELECT_COMMAND) {
		if (!app->inbox.count)
			return;
		size_t index =
			fplinux_ui_list_get_focused(app->list);

		if (index < app->inbox.count)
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
	load_inbox(app);
	populate_list(app);
}

static void app_event(struct fplinux_ui *ui,
		      const struct fplinux_ui_event *event, void *context)
{
	struct messages_app *app = context;

	(void)ui;
	if (event->type == FPLINUX_UI_EVENT_ACTIVATION &&
	    event->activation == FPLINUX_UI_ACTIVATION_OPEN) {
		load_inbox(app);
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
	return result < 0 ? 1 : 0;
}
