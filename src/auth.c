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

#include "auth.h"

#include "api.h"
#include "conversations.h"
#include "json.h"
#include "peers.h"

#include <libpurple/debug.h>
#include <libpurple/notify.h>
#include <libpurple/request.h>
#include <libpurple/util.h>

#include <string.h>

#define OPENVK_MAX_2FA_ATTEMPTS 3
#define OPENVK_MAX_ERROR_CHARS 240
#define OPENVK_MAX_TOKEN_LENGTH 4096

static void openvk_auth_prompt_2fa(OpenVkConnection *conn,
                                   const gchar *secondary_reason);
static gboolean openvk_auth_request_token(OpenVkConnection *conn,
                                          const gchar *code);
static gboolean openvk_auth_request_profile(OpenVkConnection *conn);
static void openvk_auth_token_cb(OpenVkConnection *conn, const gchar *body,
                                 gsize len, const gchar *error,
                                 gpointer user_data);
static void openvk_auth_profile_cb(OpenVkConnection *conn, const gchar *body,
                                   gsize len, const gchar *error,
                                   gpointer user_data);

static gboolean
openvk_auth_token_is_safe(const gchar *token)
{
	const guchar *cursor;
	gsize length;

	if (token == NULL || *token == '\0')
		return FALSE;

	length = strlen(token);
	if (length > OPENVK_MAX_TOKEN_LENGTH)
		return FALSE;

	for (cursor = (const guchar *)token; *cursor != '\0'; cursor++) {
		if (*cursor <= 0x20 || *cursor == 0x7F)
			return FALSE;
	}

	return TRUE;
}

static gchar *
openvk_auth_safe_server_message(OpenVkConnection *conn, const gchar *message)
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
		const gchar *end = g_utf8_offset_to_pointer(clean,
		                                            OPENVK_MAX_ERROR_CHARS);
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

static void
openvk_auth_set_token(OpenVkConnection *conn, const gchar *token)
{
	if (conn == NULL)
		return;

	if (conn->token != NULL) {
		memset(conn->token, 0, strlen(conn->token));
		g_free(conn->token);
	}

	conn->token = g_strdup(token);
}

static void
openvk_auth_report_network_error(OpenVkConnection *conn, const gchar *error)
{
	gchar *message;

	if (conn == NULL || conn->closing)
		return;

	if (g_strcmp0(error, "request timed out") == 0) {
		message = g_strdup_printf(
		    "OpenVK did not respond within %d seconds.",
		    OPENVK_HTTP_TIMEOUT_SECONDS);
		openvk_connection_error(conn, PURPLE_CONNECTION_ERROR_NETWORK_ERROR,
		                        message);
		g_free(message);
		return;
	}

	if (g_strcmp0(error, "could not start request timeout") == 0) {
		openvk_connection_error(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "Could not start the OpenVK request timer.");
		return;
	}

	{
		gchar *safe = openvk_auth_safe_server_message(conn, error);

		if (safe != NULL)
			message = g_strdup_printf("Could not connect to OpenVK: %s",
			                          safe);
		else
			message = g_strdup("Could not connect to OpenVK.");

		openvk_connection_error(conn, PURPLE_CONNECTION_ERROR_NETWORK_ERROR,
		                        message);
		g_free(message);
		g_free(safe);
	}
}

static void
openvk_auth_report_invalid_response(OpenVkConnection *conn, const gchar *body,
                                    gsize len)
{
	if (conn == NULL || conn->closing)
		return;

	if (openvk_json_is_html(body, len)) {
		openvk_connection_error(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "OpenVK returned an HTML page instead of API data. Check the "
		    "API base URL; it must point to the OpenVK API, for example "
		    "https://api.openvk.org.");
		return;
	}

	if (body == NULL || len == 0) {
		openvk_connection_error(conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		                        "OpenVK returned an empty response.");
		return;
	}

	openvk_connection_error(
	    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
	    "OpenVK returned an invalid response. Check the API base URL and "
	    "try again.");
}

static void
openvk_auth_report_api_error(OpenVkConnection *conn, gint code,
                             const gchar *server_message, gboolean token_phase)
{
	gchar *safe;
	gchar *message = NULL;
	const gchar *fallback = NULL;
	PurpleConnectionError reason = PURPLE_CONNECTION_ERROR_OTHER_ERROR;

	if (conn == NULL || conn->closing)
		return;

	if (token_phase && conn->twofa_attempts > 0 && code == 28) {
		if (conn->twofa_attempts >= OPENVK_MAX_2FA_ATTEMPTS) {
			openvk_connection_error(
			    conn, PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED,
			    "OpenVK rejected the two-factor authentication code too "
			    "many times.");
			return;
		}

		openvk_auth_prompt_2fa(
		    conn,
		    "The code was not accepted. Check the code and try again.");
		return;
	}

	safe = openvk_auth_safe_server_message(conn, server_message);

	if (safe != NULL && purple_strcasestr(safe, "IM Service is disabled")) {
		g_free(safe);
		openvk_connection_error(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "The OpenVK IM service is disabled on this instance. Ask the "
		    "administrator to enable it.");
		return;
	}

	switch (code) {
		case 5:
			reason = PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED;
			fallback = "OpenVK rejected the access token. Enter a new "
			           "token or password.";
			break;
		case 7:
			reason = PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED;
			fallback = "OpenVK denied access to this account. It may be "
			           "unactivated or restricted.";
			break;
		case 18:
			reason = PURPLE_CONNECTION_ERROR_OTHER_ERROR;
			fallback = "OpenVK has suspended this account.";
			break;
		case 9:
		case 29:
			reason = PURPLE_CONNECTION_ERROR_OTHER_ERROR;
			fallback = "OpenVK rate limit exceeded. Try again later.";
			break;
		case 28:
			reason = PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED;
			fallback = token_phase
			               ? "OpenVK rejected the username or password."
			               : "OpenVK rejected the access token. Enter a new "
			                 "token or password.";
			break;
		case 3:
			reason = PURPLE_CONNECTION_ERROR_OTHER_ERROR;
			fallback = "The OpenVK instance does not support this API "
			           "method. Check the API base URL.";
			break;
		case 100:
			reason = PURPLE_CONNECTION_ERROR_OTHER_ERROR;
			fallback = "OpenVK rejected a request parameter. This is "
			           "probably a plugin bug.";
			break;
		default:
			break;
	}

	if (safe != NULL && fallback != NULL) {
		message = g_strdup_printf("%s (OpenVK error %d: %s)", fallback,
		                          code, safe);
	} else if (safe != NULL) {
		if (code != 0)
			message = g_strdup_printf("OpenVK error %d: %s", code, safe);
		else
			message = g_strdup(safe);
	} else if (fallback != NULL) {
		message = g_strdup(fallback);
	} else if (code != 0) {
		message = g_strdup_printf("OpenVK returned error %d.", code);
	} else {
		message = g_strdup("OpenVK returned an unknown error.");
	}

	openvk_connection_error(conn, reason, message);
	g_free(message);
	g_free(safe);
}

static gchar *
openvk_auth_display_name(OpenVkConnection *conn, cJSON *profile)
{
	const gchar *first_name = openvk_json_get_string(profile, "first_name");
	const gchar *last_name = openvk_json_get_string(profile, "last_name");
	const gchar *screen_name = openvk_json_get_string(profile, "screen_name");
	gchar *name = NULL;

	if (first_name != NULL && *first_name != '\0') {
		if (last_name != NULL && *last_name != '\0')
			name = g_strdup_printf("%s %s", first_name, last_name);
		else
			name = g_strdup(first_name);
	} else if (last_name != NULL && *last_name != '\0') {
		name = g_strdup(last_name);
	} else if (screen_name != NULL && *screen_name != '\0') {
		name = g_strdup(screen_name);
	} else {
		const gchar *username = purple_account_get_username(conn->account);

		if (username != NULL && *username != '\0')
			name = g_strdup(username);
	}

	if (name == NULL || *name == '\0') {
		g_free(name);

		if (conn->user_id > 0)
			name = g_strdup_printf("u%" G_GINT64_FORMAT, conn->user_id);
		else
			name = g_strdup("OpenVK");
	}

	return name;
}

static void
openvk_auth_2fa_cancel_cb(gpointer user_data)
{
	OpenVkConnection *conn = user_data;

	if (conn == NULL || conn->closing)
		return;

	openvk_connection_error(conn,
	                        PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED,
	                        "OpenVK login was cancelled.");
}

static void
openvk_auth_2fa_ok_cb(gpointer user_data, const gchar *text)
{
	OpenVkConnection *conn = user_data;
	gchar *code;

	if (conn == NULL || conn->closing)
		return;

	code = g_strdup(text != NULL ? text : "");
	g_strstrip(code);

	if (*code == '\0') {
		g_free(code);
		openvk_auth_prompt_2fa(conn, "The two-factor code cannot be empty.");
		return;
	}

	if (!openvk_auth_token_is_safe(code)) {
		g_free(code);
		openvk_auth_prompt_2fa(
		    conn, "The two-factor code contains invalid characters.");
		return;
	}

	openvk_auth_request_token(conn, code);
	g_free(code);
}

static void
openvk_auth_prompt_2fa(OpenVkConnection *conn, const gchar *secondary_reason)
{
	gchar *secondary;
	const gchar *reason;

	if (conn == NULL || conn->closing)
		return;

	if (conn->twofa_attempts >= OPENVK_MAX_2FA_ATTEMPTS) {
		openvk_connection_error(
		    conn, PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED,
		    "OpenVK rejected the two-factor authentication code too many "
		    "times.");
		return;
	}

	conn->twofa_attempts++;
	conn->auth_state = OPENVK_AUTH_STATE_2FA;
	reason = (secondary_reason != NULL)
	             ? secondary_reason
	             : "OpenVK requires two-factor authentication.";

	secondary = g_strdup_printf(
	    "%s\n\nEnter the code from your authenticator app.", reason);

	purple_request_input(
	    conn->gc, "OpenVK", "Two-factor authentication", secondary, NULL,
	    FALSE, FALSE, NULL, "Continue", G_CALLBACK(openvk_auth_2fa_ok_cb),
	    "Cancel", G_CALLBACK(openvk_auth_2fa_cancel_cb), conn->account, NULL,
	    NULL, conn);

	g_free(secondary);
}

static gboolean
openvk_auth_request_token(OpenVkConnection *conn, const gchar *code)
{
	const gchar *username;
	const gchar *password;
	GError *error = NULL;

	if (conn == NULL || conn->closing)
		return FALSE;

	username = purple_account_get_username(conn->account);
	password = purple_connection_get_password(conn->gc);
	conn->auth_state = OPENVK_AUTH_STATE_TOKEN;

	if (!openvk_api_token_request(conn, username, password, code,
	                              openvk_auth_token_cb, NULL, &error)) {
		gchar *message = g_strdup_printf(
		    "Could not start the OpenVK login request: %s",
		    error != NULL ? error->message : "unknown error");

		openvk_connection_error(conn,
		                        PURPLE_CONNECTION_ERROR_OTHER_ERROR, message);
		g_free(message);
		if (error != NULL)
			g_error_free(error);
		return FALSE;
	}

	return TRUE;
}

static gboolean
openvk_auth_request_profile(OpenVkConnection *conn)
{
	GError *error = NULL;

	if (conn == NULL || conn->closing)
		return FALSE;

	conn->auth_state = OPENVK_AUTH_STATE_PROFILE;

	if (!openvk_api_users_get(conn, openvk_auth_profile_cb, NULL, &error)) {
		gchar *message = g_strdup_printf(
		    "Could not start the OpenVK profile request: %s",
		    error != NULL ? error->message : "unknown error");

		openvk_connection_error(conn,
		                        PURPLE_CONNECTION_ERROR_OTHER_ERROR, message);
		g_free(message);
		if (error != NULL)
			g_error_free(error);
		return FALSE;
	}

	return TRUE;
}

static void
openvk_auth_profile_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                       const gchar *error, gpointer user_data)
{
	cJSON *root;
	cJSON *response;
	cJSON *profile;
	gchar *message = NULL;
	gint code = 0;
	gboolean needs_validation = FALSE;
	gint64 user_id;
	const gchar *deactivated;
	gchar *display_name;

	(void)user_data;

	if (conn == NULL || conn->closing)
		return;

	if (error != NULL) {
		openvk_auth_report_network_error(conn, error);
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL) {
		openvk_auth_report_invalid_response(conn, body, len);
		return;
	}

	if (openvk_json_check_error(root, &code, &message, &needs_validation)) {
		if (needs_validation) {
			openvk_connection_error(
			    conn, PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED,
			    "OpenVK requires additional account validation. Complete "
			    "it in the web interface and try again.");
		} else {
			openvk_auth_report_api_error(conn, code, message, FALSE);
		}

		cJSON_Delete(root);
		g_free(message);
		return;
	}

	response = openvk_json_get_response(root);
	if (!cJSON_IsArray(response) || cJSON_GetArraySize(response) < 1) {
		cJSON_Delete(root);
		openvk_connection_error(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "OpenVK did not return the current user profile.");
		return;
	}

	profile = cJSON_GetArrayItem(response, 0);
	if (!cJSON_IsObject(profile)) {
		cJSON_Delete(root);
		openvk_connection_error(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "OpenVK returned an invalid user profile.");
		return;
	}

	deactivated = openvk_json_get_string(profile, "deactivated");
	if (deactivated != NULL) {
		if (g_strcmp0(deactivated, "banned") == 0) {
			cJSON_Delete(root);
			openvk_connection_error(
			    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
			    "OpenVK has suspended this account.");
			return;
		}

		if (g_strcmp0(deactivated, "deleted") == 0) {
			cJSON_Delete(root);
			openvk_connection_error(
			    conn, PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED,
			    "This OpenVK account has been deleted.");
			return;
		}
	}

	user_id = openvk_json_get_int64(profile, "id", conn->user_id);
	if (user_id > 0)
		conn->user_id = user_id;

	display_name = openvk_auth_display_name(conn, profile);
	purple_connection_set_display_name(conn->gc, display_name);
	g_free(display_name);

	openvk_peer_cache_user(conn, profile);

	conn->twofa_attempts = 0;

	purple_debug_info(OPENVK_DEBUG_CATEGORY,
	                  "authenticated as user %" G_GINT64_FORMAT,
	                  conn->user_id);

	cJSON_Delete(root);
	g_free(message);

	openvk_conversations_start(conn);
}

static void
openvk_auth_token_cb(OpenVkConnection *conn, const gchar *body, gsize len,
                     const gchar *error, gpointer user_data)
{
	cJSON *root;
	cJSON *object;
	cJSON *token_item;
	gchar *message = NULL;
	gint code = 0;
	gboolean needs_validation = FALSE;

	(void)user_data;

	if (conn == NULL || conn->closing)
		return;

	if (error != NULL) {
		openvk_auth_report_network_error(conn, error);
		return;
	}

	root = openvk_json_parse(body, len);
	if (root == NULL) {
		openvk_auth_report_invalid_response(conn, body, len);
		return;
	}

	if (!cJSON_IsObject(root)) {
		cJSON_Delete(root);
		openvk_auth_report_invalid_response(conn, body, len);
		return;
	}

	if (openvk_json_check_error(root, &code, &message, &needs_validation)) {
		if (needs_validation) {
			cJSON_Delete(root);
			g_free(message);
			openvk_auth_prompt_2fa(conn, NULL);
			return;
		}

		openvk_auth_report_api_error(conn, code, message, TRUE);
		cJSON_Delete(root);
		g_free(message);
		return;
	}

	object = root;
	token_item = cJSON_GetObjectItemCaseSensitive(root, "access_token");

	if (!cJSON_IsString(token_item)) {
		cJSON *response = openvk_json_get_response(root);

		if (cJSON_IsObject(response)) {
			object = response;
			token_item = cJSON_GetObjectItemCaseSensitive(
			    object, "access_token");
		}
	}

	if (!cJSON_IsString(token_item) || token_item->valuestring == NULL ||
	    *token_item->valuestring == '\0') {
		cJSON_Delete(root);
		openvk_auth_report_invalid_response(conn, body, len);
		return;
	}

	if (!openvk_auth_token_is_safe(token_item->valuestring)) {
		cJSON_Delete(root);
		openvk_connection_error(
		    conn, PURPLE_CONNECTION_ERROR_OTHER_ERROR,
		    "OpenVK returned an access token with invalid characters.");
		return;
	}

	conn->user_id = openvk_json_get_int64(object, "user_id", 0);
	openvk_auth_set_token(conn, token_item->valuestring);
	conn->twofa_attempts = 0;

	cJSON_Delete(root);
	openvk_auth_request_profile(conn);
}

void
openvk_auth_start(OpenVkConnection *conn)
{
	GError *error = NULL;
	gchar *api_base = NULL;
	const gchar *auth_mode;
	const gchar *secret;
	const gchar *api_version;

	if (conn == NULL || conn->closing)
		return;

	if (!openvk_api_base_normalize(openvk_account_get_api_base(conn->account),
	                               &api_base, &error)) {
		gchar *message = g_strdup_printf(
		    "Invalid API base URL: %s",
		    error != NULL ? error->message : "unknown error");

		openvk_connection_error(
		    conn, PURPLE_CONNECTION_ERROR_INVALID_SETTINGS, message);
		g_free(message);
		if (error != NULL)
			g_error_free(error);
		return;
	}

	conn->api_base = api_base;

	api_version = openvk_account_get_api_version(conn->account);
	if (!openvk_api_version_is_valid(api_version)) {
		openvk_connection_error(
		    conn, PURPLE_CONNECTION_ERROR_INVALID_SETTINGS,
		    "The OpenVK API version must contain only digits and dots.");
		return;
	}

	conn->api_version = g_strdup(api_version);

	if (g_ascii_strncasecmp(conn->api_base, "http://", 7) == 0 &&
	    !openvk_api_base_is_local(conn->api_base)) {
		purple_debug_warning(
		    OPENVK_DEBUG_CATEGORY,
		    "the API base uses plain HTTP; credentials are not protected");
		purple_notify_warning(
		    conn->gc, "OpenVK", "Insecure API connection",
		    "The API base uses plain HTTP. Your password, token, and "
		    "messages can be intercepted. Use HTTPS unless you trust the "
		    "network.");
	}

	auth_mode = openvk_account_get_auth_mode(conn->account);
	secret = purple_connection_get_password(conn->gc);

	if (g_ascii_strcasecmp(auth_mode, "token") == 0) {
		gchar *token;

		if (secret == NULL || *secret == '\0') {
			openvk_connection_error(
			    conn, PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED,
			    "Enter the OpenVK access token in the account settings.");
			return;
		}

		token = g_strdup(secret);
		g_strstrip(token);

		if (!openvk_auth_token_is_safe(token)) {
			g_free(token);
			openvk_connection_error(
			    conn, PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED,
			    "The access token contains spaces or control characters. "
			    "Paste it again.");
			return;
		}

		openvk_auth_set_token(conn, token);
		g_free(token);

		purple_debug_info(OPENVK_DEBUG_CATEGORY,
		                  "login: token mode, API base %s",
		                  conn->api_base);
		openvk_auth_request_profile(conn);
		return;
	}

	{
		const gchar *username = purple_account_get_username(conn->account);

		if (username == NULL || *username == '\0') {
			openvk_connection_error(
			    conn, PURPLE_CONNECTION_ERROR_INVALID_USERNAME,
			    "Enter the OpenVK login in the account settings.");
			return;
		}

		if (secret == NULL || *secret == '\0') {
			openvk_connection_error(
			    conn, PURPLE_CONNECTION_ERROR_AUTHENTICATION_FAILED,
			    "Enter the OpenVK password in the account settings.");
			return;
		}
	}

	purple_debug_info(OPENVK_DEBUG_CATEGORY,
	                  "login: password mode, API base %s", conn->api_base);
	openvk_auth_request_token(conn, NULL);
}
