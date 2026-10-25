/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02111-1301  USA
 */

#include "openvk.h"

#include "auth.h"
#include "conversations.h"
#include "http.h"
#include "longpoll.h"
#include "messages.h"
#include "peers.h"

#include <libpurple/conversation.h>
#include <libpurple/debug.h>
#include <libpurple/plugin.h>
#include <libpurple/request.h>
#include <libpurple/signals.h>

#include <string.h>

OpenVkConnection *
openvk_connection_new(PurpleConnection *gc)
{
	OpenVkConnection *conn;

	g_return_val_if_fail(gc != NULL, NULL);

	conn = g_new0(OpenVkConnection, 1);
	conn->gc = gc;
	conn->account = purple_connection_get_account(gc);
	conn->closing = FALSE;
	conn->auth_state = OPENVK_AUTH_STATE_NONE;
	openvk_peers_init(conn);
	openvk_conversations_init(conn);
	openvk_messages_init(conn);

	gc->proto_data = conn;
	return conn;
}

void
openvk_connection_free(OpenVkConnection *conn)
{
	if (conn == NULL)
		return;

	conn->closing = TRUE;
	openvk_http_request_cancel_all(conn);
	openvk_longpoll_stop(conn);
	openvk_conversations_free(conn);
	openvk_messages_free(conn);
	openvk_peers_free(conn);

	if (conn->gc != NULL && conn->gc->proto_data == conn)
		conn->gc->proto_data = NULL;

	if (conn->token != NULL) {
		memset(conn->token, 0, strlen(conn->token));
		g_free(conn->token);
	}

	g_free(conn->api_base);
	g_free(conn->api_version);
	g_free(conn);
}

void
openvk_connection_error(OpenVkConnection *conn, PurpleConnectionError reason,
                        const char *message)
{
	if (conn == NULL || conn->gc == NULL || conn->closing)
		return;

	conn->closing = TRUE;

	/*
	 * Do not log the description here.  libpurple logs it in its own
	 * "connection" category, and the description must already be safe:
	 * it must never contain a password, token, or raw server response.
	 */
	purple_debug_info(OPENVK_DEBUG_CATEGORY,
	                  "connection error (reason %d)", (gint)reason);

	purple_connection_error_reason(conn->gc, reason, message);
}

const char *
openvk_account_get_api_base(PurpleAccount *account)
{
	const char *value;

	value = purple_account_get_string(account, "server",
	                                  OPENVK_DEFAULT_API_BASE);
	return (value != NULL && *value != '\0') ? value : OPENVK_DEFAULT_API_BASE;
}

const char *
openvk_account_get_auth_mode(PurpleAccount *account)
{
	const char *value;

	value = purple_account_get_string(account, "auth_mode",
	                                  OPENVK_DEFAULT_AUTH_MODE);
	return (value != NULL && *value != '\0') ? value : OPENVK_DEFAULT_AUTH_MODE;
}

const char *
openvk_account_get_api_version(PurpleAccount *account)
{
	const char *value;

	value = purple_account_get_string(account, "api_version",
	                                  OPENVK_DEFAULT_API_VERSION);
	return (value != NULL && *value != '\0') ? value
	                                        : OPENVK_DEFAULT_API_VERSION;
}

const char *
openvk_account_get_client_name(PurpleAccount *account)
{
	const char *value;

	value = purple_account_get_string(account, "client_name",
	                                  OPENVK_DEFAULT_CLIENT_NAME);
	return (value != NULL && *value != '\0') ? value
	                                        : OPENVK_DEFAULT_CLIENT_NAME;
}

gboolean
openvk_account_get_download_avatars(PurpleAccount *account)
{
	return purple_account_get_bool(account, "download_avatars", TRUE);
}

void
openvk_login(PurpleAccount *account)
{
	PurpleConnection *gc;
	OpenVkConnection *conn;

	g_return_if_fail(account != NULL);

	gc = purple_account_get_connection(account);
	g_return_if_fail(gc != NULL);

	conn = openvk_connection_new(gc);
	g_return_if_fail(conn != NULL);

	purple_connection_set_state(gc, PURPLE_CONNECTING);
	purple_connection_set_display_name(gc, purple_account_get_username(account));

	purple_debug_info(OPENVK_DEBUG_CATEGORY, "login requested (auth mode %s)",
	                  openvk_account_get_auth_mode(account));

	purple_signal_connect(purple_conversations_get_handle(),
	                      "conversation-created", conn,
	                      PURPLE_CALLBACK(openvk_messages_conversation_created),
	                      conn);

	openvk_auth_start(conn);
}

void
openvk_close(PurpleConnection *gc)
{
	OpenVkConnection *conn;

	g_return_if_fail(gc != NULL);

	conn = gc->proto_data;
	if (conn != NULL) {
		conn->closing = TRUE;

		purple_request_close_with_handle(gc);

		purple_signal_disconnect(purple_conversations_get_handle(),
		                        "conversation-created", NULL,
		                        PURPLE_CALLBACK(openvk_messages_conversation_created));

		openvk_connection_free(conn);
	}

	purple_debug_info(OPENVK_DEBUG_CATEGORY, "connection closed");
}
