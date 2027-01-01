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

#include "format.h"

#include "json.h"

#include <glib.h>
#include <string.h>

#include <libpurple/util.h>

static gchar *
openvk_format_dup_field(cJSON *object, const gchar *key)
{
    const gchar *value;

    value = openvk_json_get_string(object, key);
    if (value == NULL || *value == '\0')
        return NULL;
    return g_strdup(value);
}

static gchar *
openvk_format_photo_url(cJSON *photo)
{
    cJSON *sizes;
    cJSON *size;
    const gchar *best_url = NULL;
    gint64 best_width = -1;

    if (!cJSON_IsObject(photo))
        return NULL;

    sizes = cJSON_GetObjectItemCaseSensitive(photo, "sizes");
    if (cJSON_IsArray(sizes)) {
        cJSON_ArrayForEach(size, sizes) {
            const gchar *url;
            gint64 width;

            if (!cJSON_IsObject(size))
                continue;
            url = openvk_json_get_string(size, "url");
            if (url == NULL || *url == '\0')
                continue;
            width = openvk_json_get_int64(size, "width", 0);
            if (width > best_width) {
                best_width = width;
                best_url = url;
            }
        }
    }

    if (best_url != NULL)
        return g_strdup(best_url);

    /* Common fallbacks for simplified mock/real payloads. */
    {
        const gchar *fallbacks[] = {"photo_604", "photo_256", "photo_130",
                                     "photo_807", "url", NULL};
        gint i;

        for (i = 0; fallbacks[i] != NULL; i++) {
            const gchar *url = openvk_json_get_string(photo, fallbacks[i]);
            if (url != NULL && *url != '\0')
                return g_strdup(url);
        }
    }

    return NULL;
}

static gchar *
openvk_format_attachment_item(cJSON *item)
{
    const gchar *type;
    cJSON *object;
    gchar *url = NULL;
    gchar *label = NULL;
    gchar *result;

    if (!cJSON_IsObject(item))
        return NULL;

    type = openvk_json_get_string(item, "type");
    if (type == NULL || *type == '\0')
        type = "attachment";

    object = cJSON_GetObjectItemCaseSensitive(item, type);
    if (!cJSON_IsObject(object))
        object = item;

    if (g_strcmp0(type, "photo") == 0) {
        url = openvk_format_photo_url(object);
        label = g_strdup("photo");
    } else if (g_strcmp0(type, "video") == 0) {
        url = openvk_format_dup_field(object, "player");
        if (url == NULL)
            url = openvk_format_dup_field(object, "url");
        label = openvk_format_dup_field(object, "title");
        if (label == NULL)
            label = g_strdup("video");
    } else if (g_strcmp0(type, "doc") == 0 ||
               g_strcmp0(type, "document") == 0) {
        url = openvk_format_dup_field(object, "url");
        label = openvk_format_dup_field(object, "title");
        if (label == NULL)
            label = g_strdup("document");
    } else if (g_strcmp0(type, "audio") == 0 ||
               g_strcmp0(type, "voice") == 0) {
        url = openvk_format_dup_field(object, "url");
        label = openvk_format_dup_field(object, "title");
        if (label == NULL)
            label = g_strdup(type);
    } else if (g_strcmp0(type, "link") == 0) {
        url = openvk_format_dup_field(object, "url");
        label = openvk_format_dup_field(object, "title");
        if (label == NULL)
            label = g_strdup("link");
    } else if (g_strcmp0(type, "sticker") == 0) {
        url = openvk_format_photo_url(object);
        if (url == NULL)
            url = openvk_format_dup_field(object, "photo_256");
        label = g_strdup("sticker");
    } else {
        url = openvk_format_dup_field(object, "url");
        if (url == NULL)
            url = openvk_format_dup_field(object, "player");
        label = g_strdup(type);
    }

    if (url == NULL || *url == '\0') {
        result = g_strdup_printf("[%s]", type);
        g_free(label);
        return result;
    }

    {
        GString *piece = g_string_new(NULL);
        gchar *safe_url = g_markup_escape_text(url, -1);
        gchar *safe_label = g_markup_escape_text(label != NULL ? label : type,
                                                 -1);

        g_string_append_printf(piece, "<a href=\"%s\">%s</a>", safe_url,
                               safe_label);
        g_free(safe_url);
        g_free(safe_label);
        g_free(url);
        g_free(label);
        return g_string_free(piece, FALSE);
    }
}

gchar *
openvk_format_attachments(cJSON *attachments)
{
    cJSON *item;
    GString *out;
    gboolean first = TRUE;

    if (!cJSON_IsArray(attachments) || cJSON_GetArraySize(attachments) == 0)
        return NULL;

    out = g_string_new("Attachments: ");
    cJSON_ArrayForEach(item, attachments) {
        gchar *piece = openvk_format_attachment_item(item);

        if (piece == NULL)
            continue;
        if (!first)
            g_string_append(out, ", ");
        g_string_append(out, piece);
        g_free(piece);
        first = FALSE;
    }

    if (first) {
        g_string_free(out, TRUE);
        return NULL;
    }

    return g_string_free(out, FALSE);
}

static gchar *
openvk_format_bracket_content(const gchar *escaped, gsize start, gsize end,
                              gsize *consumed)
{
    /* escaped is already HTML-escaped.  start points at '['. */
    gchar *content;
    gchar *pipe;
    gchar *left;
    gchar *right;
    gchar *result;

    content = g_strndup(escaped + start + 1, end - start - 1);
    pipe = strchr(content, '|');

    if (pipe != NULL) {
        *pipe = '\0';
        left = g_strstrip(content);
        right = g_strstrip(pipe + 1);

        if (*left != '\0' && *right != '\0' &&
            (g_str_has_prefix(left, "http://") ||
             g_str_has_prefix(left, "https://"))) {
            result = g_strdup_printf("<a href=\"%s\">%s</a>", left, right);
        } else if (*left != '\0' && *right != '\0' &&
                   (g_str_has_prefix(right, "http://") ||
                    g_str_has_prefix(right, "https://"))) {
            result = g_strdup_printf("<a href=\"%s\">%s</a>", right, left);
        } else if (*right != '\0' &&
                   (g_str_has_prefix(left, "id") ||
                    g_str_has_prefix(left, "club") ||
                    g_str_has_prefix(left, "public") ||
                    g_str_has_prefix(left, "group") ||
                    g_str_has_prefix(left, "u")) &&
                   left[strcspn(left, "0123456789")] != '\0' &&
                   strspn(left + strcspn(left, "0123456789"),
                          "0123456789") ==
                       strlen(left + strcspn(left, "0123456789"))) {
            result = g_strdup(right);
        } else {
            result = g_strdup_printf("[%s|%s]", left, right);
        }

        g_free(content);
        *consumed = end - start + 1;
        return result;
    }

    if (g_strcmp0(content, "all") == 0) {
        g_free(content);
        *consumed = end - start + 1;
        return g_strdup("@all");
    }
    if (g_strcmp0(content, "online") == 0) {
        g_free(content);
        *consumed = end - start + 1;
        return g_strdup("@online");
    }
    if (g_str_has_prefix(content, "http://") ||
        g_str_has_prefix(content, "https://")) {
        gchar *url = g_strdup(content);
        gchar *result2 = g_strdup_printf("<a href=\"%s\">%s</a>", url, url);

        g_free(url);
        g_free(content);
        *consumed = end - start + 1;
        return result2;
    }

    {
        gchar *wrapped = g_strdup_printf("[%s]", content);

        g_free(content);
        *consumed = end - start + 1;
        return wrapped;
    }
}

gchar *
openvk_format_vk_text(const gchar *text)
{
    const gchar *escaped;
    GString *brackets;
    gsize i = 0;
    gsize length;

    if (text == NULL)
        return g_strdup("");

    escaped = g_markup_escape_text(text, -1);
    length = strlen(escaped);
    brackets = g_string_new(NULL);

    while (i < length) {
        if (escaped[i] == '[') {
            gsize j;

            for (j = i + 1; j < length && j < i + 512; j++) {
                if (escaped[j] == ']')
                    break;
            }
            if (j < length && escaped[j] == ']') {
                gsize consumed = 0;
                gchar *replacement =
                    openvk_format_bracket_content(escaped, i, j, &consumed);

                g_string_append(brackets, replacement);
                g_free(replacement);
                i += consumed;
                continue;
            }
        }
        g_string_append_c(brackets, escaped[i]);
        i++;
    }

    g_free((gchar *)escaped);

    /* Linkify bare URLs outside tags. */
    {
        GString *linked = g_string_new(NULL);
        gsize k = 0;
        gsize len = brackets->len;
        const gchar *str = brackets->str;

        while (k < len) {
            if (str[k] == '<') {
                /* Copy a tag verbatim. */
                gsize tag_end = k;
                while (tag_end < len && str[tag_end] != '>')
                    tag_end++;
                if (tag_end < len) {
                    g_string_append_len(linked, str + k, tag_end - k + 1);
                    k = tag_end + 1;
                    continue;
                }
            }

            if (g_str_has_prefix(str + k, "http://") ||
                g_str_has_prefix(str + k, "https://")) {
                gsize url_start = k;
                gsize url_end = k;

                while (url_end < len && !g_ascii_isspace(str[url_end]) &&
                       str[url_end] != '<')
                    url_end++;

                {
                    gchar *url = g_strndup(str + url_start, url_end - url_start);
                    gchar *safe_url = g_markup_escape_text(url, -1);

                    g_string_append_printf(linked,
                                           "<a href=\"%s\">%s</a>", safe_url,
                                           safe_url);
                    g_free(safe_url);
                    g_free(url);
                }
                k = url_end;
                continue;
            }

            g_string_append_c(linked, str[k]);
            k++;
        }

        g_string_free(brackets, TRUE);
        brackets = linked;
    }

    /* Newlines to <br>. */
    {
        GString *final = g_string_new(NULL);
        const gchar *cursor = brackets->str;

        while (*cursor != '\0') {
            if (*cursor == '\n') {
                g_string_append(final, "<br>");
                cursor++;
            } else if (*cursor == '\r') {
                cursor++;
            } else {
                g_string_append_c(final, *cursor);
                cursor++;
            }
        }

        g_string_free(brackets, TRUE);
        return g_string_free(final, FALSE);
    }
}

gchar *
openvk_format_outgoing_plain(const gchar *markup)
{
    gchar *xhtml = NULL;
    gchar *plain = NULL;

    /*
     * What the IM UI hands to a non-HTML protocol is marked-up HTML
     * (e.g. "<b>hi</b>").  The OpenVK API expects the plain text of the
     * message, so feed the markup through libpurple's own converter
     * and send the destination produced for plain text -- never the
     * XHTML destination.  Both outputs are always allocated when the
     * input is non-NULL; free the unused one right away.
     */
    if (markup == NULL)
        return g_strdup("");

    purple_markup_html_to_xhtml(markup, &xhtml, &plain);

    g_free(xhtml);

    return (plain != NULL) ? plain : g_strdup("");
}

gchar *
openvk_format_message(const gchar *text, cJSON *attachments)
{
    gchar *text_part = openvk_format_vk_text(text);
    gchar *attachment_part = openvk_format_attachments(attachments);
    gchar *result;

    if (attachment_part == NULL || *attachment_part == '\0') {
        result = text_part;
    } else if (text_part == NULL || *text_part == '\0') {
        g_free(text_part);
        result = attachment_part;
    } else {
        result = g_strdup_printf("%s<br>%s", text_part, attachment_part);
        g_free(text_part);
        g_free(attachment_part);
    }

    if (result == NULL)
        result = g_strdup("");
    return result;
}
