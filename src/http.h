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

#ifndef OPENVK_HTTP_H
#define OPENVK_HTTP_H

#include "openvk.h"

#define OPENVK_HTTP_TIMEOUT_SECONDS 30

#define OPENVK_HTTP_ERROR (openvk_http_error_quark())

GQuark openvk_http_error_quark(void);

/*
 * Called on the libpurple main loop.  body is only valid for the duration of
 * the callback; copy it if it is needed later.  Exactly one of body and error
 * is non-NULL.
 */
typedef void (*OpenVkHttpCallback)(OpenVkConnection *conn, const char *body,
                                   gsize body_len, const char *error,
                                   gpointer user_data);

/*
 * Start a single POST form request.  Only one request may be active per
 * connection.  The request is stored in conn->request and can be cancelled
 * with openvk_http_request_cancel().
 *
 * Returns TRUE when the request was started or completed synchronously.  A
 * synchronous completion still delivers the callback before returning.
 */
gboolean openvk_http_post(OpenVkConnection *conn, const char *url,
                          const char *form_body, const char *bearer_token,
                          guint timeout_seconds, OpenVkHttpCallback callback,
                          gpointer user_data, GError **error);

void openvk_http_request_cancel(OpenVkHttpRequest *request);

#endif /* OPENVK_HTTP_H */
