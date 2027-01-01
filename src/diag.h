/*
 * OpenVK protocol plugin for Pidgin/libpurple.
 *
 * Copyright (C) 2026 moloo4ni
 *
 * Diagnostics helpers shared by every component (DX-06/DX-07/DX-10):
 * the per-account "debug_log" gate, the verbose-only debug channel, the
 * server-text sanitizer, and the uniform operation-error detail.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02111-1301  USA.
 */

#ifndef OPENVK_DIAG_H
#define OPENVK_DIAG_H

#include "openvk.h"

/*
 * Debug logging (DX-06): the per-account "debug_log" switch.
 *
 * FALSE (the default): the debug stream keeps the important lines only --
 * errors, warnings and connection state changes.
 * TRUE: additionally the verbose detail that helps diagnosing a problem
 * (the per-request HTTP trace, retry attempts and delays, long-poll
 * cycles).
 *
 * The switch NEVER changes functional behaviour and NEVER controls
 * Pidgin/libpurple's own global logging: it is re-read per call, so two
 * accounts of the same Pidgin profile log independently.
 */
gboolean openvk_account_get_debug_log(PurpleAccount *account);

/*
 * Verbose debug line: emitted (category OPENVK_DEBUG_CATEGORY, level info)
 * only while the connection's account has "debug_log" enabled.  The
 * format MUST end with a newline: libpurple 2.14 appends nothing itself,
 * so a missing '\n' merges lines in Pidgin's debug window.
 */
void openvk_debug_verbose(OpenVkConnection *conn, const gchar *format, ...)
    G_GNUC_PRINTF(2, 3);

/*
 * Classes of an operation failure, as far as the plugin layers can
 * distinguish them (the HTTP layer of libpurple 2.14 reports TCP and
 * HTTP failures through the same error string, so one transport class
 * is honest for both):
 *   TRANSPORT  the request failed on the wire (network/HTTP error text)
 *   REQUEST    the request could not even be started locally
 *   INVALID    the server answer could not be parsed as JSON
 *   API        a valid answer carried an OpenVK error envelope
 */
typedef enum {
	OPENVK_ERROR_CLASS_TRANSPORT = 0,
	OPENVK_ERROR_CLASS_REQUEST,
	OPENVK_ERROR_CLASS_INVALID,
	OPENVK_ERROR_CLASS_API
} OpenVkErrorClass;

/*
 * Safe server-supplied text for any user-visible or logged message:
 * control characters become spaces, blanks and invalid UTF-8 are
 * dropped, the result is truncated to 240 characters, and a message that
 * contains the account's password or token is dropped entirely (NULL).
 * Caller frees.
 */
gchar *openvk_safe_server_text(OpenVkConnection *conn, const gchar *message);

/*
 * Uniform failure detail for user-visible operation errors (DX-10) and
 * the log lines that mirror them:
 *   (OpenVK error 15): Access denied          -- API class with server text
 *   (OpenVK error 15): the server sent no description
 *   (network error): Unable to connect ...   -- transport class
 *   (request error): The access token is empty. -- launch failure
 *   (invalid server response)                -- unparseable answer
 * The numeric code is always present for the API class, server-supplied
 * text is sanitized, and unknown codes get no invented meaning.
 * Caller frees.
 */
gchar *openvk_error_detail(OpenVkConnection *conn, OpenVkErrorClass klass,
                           gint api_code, const gchar *raw);

#endif /* OPENVK_DIAG_H */
