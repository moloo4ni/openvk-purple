#include <glib.h>

#include "format.h"

static void
test_plain(void)
{
    gchar *out = openvk_format_vk_text("hello <b>world</b>\nsecond");
    g_assert_cmpstr(out, ==, "hello &lt;b&gt;world&lt;/b&gt;<br>second");
    g_free(out);
}

static void
test_mention(void)
{
    gchar *out = openvk_format_vk_text("[id123|Bob] said hi");
    g_assert_cmpstr(out, ==, "Bob said hi");
    g_free(out);
}

static void
test_link(void)
{
    gchar *out = openvk_format_vk_text("[https://example.com|site]");
    g_assert_cmpstr(out, ==, "<a href=\"https://example.com\">site</a>");
    g_free(out);
}

static void
test_bare_url(void)
{
    gchar *out = openvk_format_vk_text("see https://example.com/path");
    g_assert_cmpstr(out, ==, "see <a href=\"https://example.com/path\">https://example.com/path</a>");
    g_free(out);
}

static void
test_all_online(void)
{
    gchar *out = openvk_format_vk_text("[all] [online]");
    g_assert_cmpstr(out, ==, "@all @online");
    g_free(out);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/format/plain", test_plain);
    g_test_add_func("/format/mention", test_mention);
    g_test_add_func("/format/link", test_link);
    g_test_add_func("/format/bare-url", test_bare_url);
    g_test_add_func("/format/all-online", test_all_online);
    return g_test_run();
}
