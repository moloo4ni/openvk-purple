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

#ifndef OPENVK_PEERS_H
#define OPENVK_PEERS_H

#include "json.h"
#include "openvk.h"

struct _OpenVkPeer {
	gchar *name;
	gchar *alias;
	gchar *photo_100;
	gchar *photo_200;
	gchar *avatar_url_active;
	gint64 chat_id;
	gboolean is_group;
	gboolean online;
	gboolean has_online;
	gboolean avatar_queued;
	gboolean avatar_active;
	gboolean avatar_done;
};

void openvk_peers_init(OpenVkConnection *conn);
void openvk_peers_free(OpenVkConnection *conn);

OpenVkPeer *openvk_peer_lookup(OpenVkConnection *conn, const gchar *name);
OpenVkPeer *openvk_peer_ensure_user(OpenVkConnection *conn, gint64 user_id);
OpenVkPeer *openvk_peer_ensure_group(OpenVkConnection *conn, gint64 group_id);
OpenVkPeer *openvk_peer_cache_user(OpenVkConnection *conn, cJSON *user);
OpenVkPeer *openvk_peer_cache_group(OpenVkConnection *conn, cJSON *group);
void openvk_peer_cache_chat_photo(OpenVkConnection *conn, gint64 chat_id,
                                  cJSON *settings, gboolean complete);

void openvk_peer_show_buddy(OpenVkConnection *conn, OpenVkPeer *peer);
void openvk_peer_update_blist(OpenVkConnection *conn, OpenVkPeer *peer);
void openvk_peer_set_online(OpenVkConnection *conn, OpenVkPeer *peer,
                            gboolean online);
void openvk_peer_update_online_user(OpenVkConnection *conn, gint64 user_id,
                                    gboolean online);

gchar *openvk_peer_user_name(gint64 user_id);
gchar *openvk_peer_group_name(gint64 group_id);
gboolean openvk_peer_name_parse(const gchar *name, gint64 *id,
                                gboolean *is_group);
const gchar *openvk_peer_get_alias(OpenVkPeer *peer);

#endif /* OPENVK_PEERS_H */
