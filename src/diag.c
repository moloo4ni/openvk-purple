/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02111-1307  USA.
 */

#include "diag.h"

#include <libpurple/debug.h>

#include <stdarg.h>
#include <string.h>

/* Shared cap for user-visible server error text (DX-10 messages). */
#define OPENVK_MAX_ERROR_CHARS 240

gboolean
openvk_account_get_debug_log(PurpleAccount *account)
{
	return purple_account_get_bool(account, "debug_log", FALSE);
}

void
openvk_debug_verbose(OpenVkConnection *conn, const gchar *format, ...)
{
	va_list args;
	gchar *text;

	if (conn == NULL || conn->account == NULL)
		return;
	if (!openvk_account_get_debug_log(conn->account))
		return;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);

	if (text != NULL) {
		purple_debug_info(OPENVK_DEBUG_CATEGORY, "%s", text);
		g_free(text);
	}
}

/*
 * Moved here from auth.c (DX-10) so every operation report can use the
 * same guard: no control characters, no invalid UTF-8, no endless text,
 * and nothing that echoes the account's password or token.
 */
gchar *
openvk_safe_server_text(OpenVkConnection *conn, const gchar *message)
{
	gchar *clean;
	gchar *cursor;
	const gchar *token;
	const gchar *password;
	gsize characters;

	if (message == NULL || *message == '\0')
		return NULL;

	clean = g_strdup(message);

	for (cursor = clean; *cursor != '\0'; cursor++) {
		guchar value = (guchar)*cursor;

		if (value < 0x20 || value == 0x7F)
			*cursor = ' ';
	}

	g_strstrip(clean);

	if (*clean == '\0' || !g_utf8_validate(clean, -1, NULL)) {
		g_free(clean);
		return NULL;
	}

	characters = g_utf8_strlen(clean, -1);
	if (characters > OPENVK_MAX_ERROR_CHARS) {
		const gchar *end =
		    g_utf8_offset_to_pointer(clean, OPENVK_MAX_ERROR_CHARS);
		gchar *shortened = g_strndup(clean, end - clean);

		g_free(clean);
		clean = shortened;
	}

	token = (conn != NULL) ? conn->token : NULL;
	password = (conn != NULL && conn->gc != NULL)
	               ? purple_connection_get_password(conn->gc)
	               : NULL;

	if ((token != NULL && *token != '\0' && strstr(clean, token) != NULL) ||
	    (password != NULL && *password != '\0' &&
	     strstr(clean, password) != NULL)) {
		g_free(clean);
		return NULL;
	}

	return clean;
}

gchar *
openvk_error_detail(OpenVkConnection *conn, OpenVkErrorClass klass,
                    gint api_code, const gchar *raw)
{
	gchar *safe;
	gchar *detail;

	switch (klass) {
	case OPENVK_ERROR_CLASS_API:
		safe = openvk_safe_server_text(conn, raw);
		detail = g_strdup_printf("(OpenVK error %d): %s", api_code,
		                        safe != NULL
		                            ? safe
		                            : "the server sent no description");
		g_free(safe);
		return detail;
	case OPENVK_ERROR_CLASS_TRANSPORT:
		safe = openvk_safe_server_text(conn, raw);
		detail = g_strdup_printf(
		    "(network error): %s",
		    safe != NULL ? safe : "the server is unreachable");
		g_free(safe);
		return detail;
	case OPENVK_ERROR_CLASS_REQUEST:
		safe = openvk_safe_server_text(conn, raw);
		detail =
		    g_strdup_printf("(request error): %s",
		                    safe != NULL ? safe : "unknown error");
		g_free(safe);
		return detail;
	case OPENVK_ERROR_CLASS_INVALID:
	default:
		return g_strdup("(invalid server response)");
	}
}
