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

#ifndef OPENVK_API_H
#define OPENVK_API_H

#include "http.h"

#define OPENVK_API_ERROR (openvk_api_error_quark())

GQuark openvk_api_error_quark(void);

gboolean openvk_api_base_normalize(const char *raw, gchar **out,
                                   GError **error);
gboolean openvk_api_base_is_local(const gchar *base);
gboolean openvk_api_version_is_valid(const gchar *version);

gboolean openvk_api_token_request(OpenVkConnection *conn,
                                  const gchar *username,
                                  const gchar *password,
                                  const gchar *code,
                                  OpenVkHttpCallback callback,
                                  gpointer user_data, GError **error);

gboolean openvk_api_users_get(OpenVkConnection *conn,
                              OpenVkHttpCallback callback,
                              gpointer user_data, GError **error);

/*
 * Append a query/form value with percent-encoding.  The key is a literal and
 * is not encoded.
 */
void openvk_api_append_encoded(GString *out, const gchar *value);
gboolean openvk_api_append_pair(GString *out, const gchar *key,
                                const gchar *value);

/*
 * Call a regular API method through POST with the bearer token.  query is an
 * already encoded form string without a leading '?', sent in the POST body.
 * The API version is added automatically; parameters are not re-encoded.
 */
gboolean openvk_api_method_request(OpenVkConnection *conn,
                                   const gchar *method, const gchar *query,
                                   OpenVkHttpCallback callback,
                                   gpointer user_data, GError **error);


gboolean openvk_api_messages_send(OpenVkConnection *conn, gint64 peer_id,
                                  const gchar *message, gint64 random_id,
                                  OpenVkHttpCallback callback,
                                  gpointer user_data, GError **error);

gboolean openvk_api_messages_get_history(OpenVkConnection *conn, gint64 peer_id,
                                        gint count, gint64 start_message_id,
                                        gint rev, gboolean extended,
                                        const gchar *fields,
                                        OpenVkHttpCallback callback,
                                        gpointer user_data, GError **error);

gboolean openvk_api_messages_get_by_id(OpenVkConnection *conn,
                                      const gchar *message_ids,
                                      gboolean extended, const gchar *fields,
                                      OpenVkHttpCallback callback,
                                      gpointer user_data, GError **error);

gboolean openvk_api_messages_mark_as_read(OpenVkConnection *conn,
                                         gint64 peer_id,
                                         gint64 start_message_id,
                                         gboolean mark_conversation_as_read,
                                         OpenVkHttpCallback callback,
                                         gpointer user_data, GError **error);


gboolean openvk_api_chat_get_conversation_members(OpenVkConnection *conn,
                                                  gint64 peer_id,
                                                  gboolean extended,
                                                  OpenVkHttpCallback callback,
                                                  gpointer user_data,
                                                  GError **error);


gboolean openvk_api_chat_remove_user(OpenVkConnection *conn, gint64 chat_id,
                                     gint64 user_id,
                                     OpenVkHttpCallback callback,
                                     gpointer user_data, GError **error);

gboolean openvk_api_chat_add_user(OpenVkConnection *conn, gint64 chat_id,
                                  gint64 user_id,
                                  OpenVkHttpCallback callback,
                                  gpointer user_data, GError **error);

gboolean openvk_api_chat_edit_title(OpenVkConnection *conn, gint64 chat_id,
                                    const gchar *title,
                                    OpenVkHttpCallback callback,
                                    gpointer user_data, GError **error);

#endif /* OPENVK_API_H */
