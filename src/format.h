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

#ifndef OPENVK_FORMAT_H
#define OPENVK_FORMAT_H

#include "json.h"

#include <glib.h>

gchar *openvk_format_vk_text(const gchar *text);
gchar *openvk_format_attachments(cJSON *attachments);
gchar *openvk_format_message(const gchar *text, cJSON *attachments);

/*
 * Convert the outgoing HTML markup that a Pidgin conversation passes to
 * the prpl into the plain text expected by the OpenVK API (messages.send
 * "message" parameter).  NULL is mapped to an empty string.  The result
 * must be freed with g_free().
 */
gchar *openvk_format_outgoing_plain(const gchar *markup);

#endif /* OPENVK_FORMAT_H */
