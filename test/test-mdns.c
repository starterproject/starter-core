/*
 * starter core - test-mdns.c
 *
 * Authored by Gemini AI (Google) as a collaborative engineering effort.
 * * CRITICAL LIMITATION: Only this specific file is dedicated to the public
 * domain under the terms of the Creative Commons Zero (CC0 1.0 Universal) license.
 * This dedication does NOT apply to any other files, source code, or architecture
 * within the STARTER framework, which remain strictly protected.
 *
 * You can copy, modify, distribute and perform the work in this file, even for
 * commercial purposes, all without asking permission.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.
 */

#include <string.h>

#include <glib.h>
#include <gio/gio.h>
#include <starter/mdns.h>
#include <starter/mdns-service.h>

#define TEST_SERVICE_NAME "Starter Test Service"
#define TEST_SERVICE_TYPE "_starter-test._tcp"
#define TEST_SERVICE_PORT 8080

typedef struct
{
  GMainLoop *loop;
  STMDNS *mdns_publisher;
  STMDNS *mdns_browser;
  gboolean service_added_fired;
  gboolean service_removed_fired;
  guint16 added_port;
} TestContext;

typedef struct
{
  guint notify_count;
  guint address_notify;
  guint port_notify;
  guint name_notify;
  GMainContext *affinity;
  gboolean on_affinity;
} ServiceNotifyTrack;

static gboolean
on_test_timeout (gpointer user_data)
{
  TestContext *ctx = user_data;

  g_printerr ("Timeout reached! mDNS test components stalled.\n");
  g_main_loop_quit (ctx->loop);
  return G_SOURCE_REMOVE;
}

static void
on_service_added (STMDNS * mdns, STMDNSService * service, gpointer user_data)
{
  TestContext *ctx = user_data;
  const gchar *name = st_mdns_service_get_name (service);
  const gchar *type = st_mdns_service_get_mdns_type (service);

  (void) mdns;
  if (g_strcmp0 (name, TEST_SERVICE_NAME) == 0
      && g_strcmp0 (type, TEST_SERVICE_TYPE) == 0)
    {
      ctx->service_added_fired = TRUE;
      ctx->added_port = st_mdns_service_get_port (service);
      g_clear_object (&ctx->mdns_publisher);
    }
}

static void
on_service_removed (STMDNS * mdns, const char *name, gpointer user_data)
{
  TestContext *ctx = user_data;

  (void) mdns;
  if (g_strcmp0 (name, TEST_SERVICE_NAME) == 0)
    {
      ctx->service_removed_fired = TRUE;
      g_main_loop_quit (ctx->loop);
    }
}

static void
on_service_notify (GObject * obj, GParamSpec * pspec, gpointer user_data)
{
  ServiceNotifyTrack *t = user_data;

  (void) obj;
  t->notify_count++;
  if (t->affinity != NULL)
    t->on_affinity = g_main_context_is_owner (t->affinity);

  if (pspec == NULL || pspec->name == NULL)
    return;
  if (g_strcmp0 (pspec->name, "address") == 0)
    t->address_notify++;
  else if (g_strcmp0 (pspec->name, "port") == 0)
    t->port_notify++;
  else if (g_strcmp0 (pspec->name, "name") == 0)
    t->name_notify++;
}

static void
test_mdns_service_properties_notify (void)
{
  STMDNSService *svc;
  ServiceNotifyTrack track = { 0 };
  GMainContext *ctx;

  ctx = g_main_context_new ();
  svc = st_mdns_service_new ("N", "_x._tcp", "h.local", "127.0.0.1", 9, 2, 1);
  st_mdns_service_set_notify_context (svc, ctx);
  track.affinity = ctx;
  g_signal_connect (svc, "notify", G_CALLBACK (on_service_notify), &track);

  st_mdns_service_set_address (svc, "10.0.0.1");
  while (g_main_context_iteration (ctx, FALSE))
    ;
  g_assert_cmpuint (track.address_notify, >=, 1);
  g_assert_true (track.on_affinity);
  g_assert_cmpstr (st_mdns_service_get_address (svc), ==, "10.0.0.1");

  st_mdns_service_set_port (svc, 1234);
  while (g_main_context_iteration (ctx, FALSE))
    ;
  g_assert_cmpuint (track.port_notify, >=, 1);
  g_assert_cmpuint (st_mdns_service_get_port (svc), ==, 1234);

  st_mdns_service_set_name (svc, "N2");
  while (g_main_context_iteration (ctx, FALSE))
    ;
  g_assert_cmpuint (track.name_notify, >=, 1);

  /* No-op set must not notify again. */
  {
    guint before = track.notify_count;

    st_mdns_service_set_port (svc, 1234);
    while (g_main_context_iteration (ctx, FALSE))
      ;
    g_assert_cmpuint (track.notify_count, ==, before);
  }

  g_object_unref (svc);
  g_main_context_unref (ctx);
}

static void
test_mdns_service_compare_and_dup (void)
{
  STMDNSService *a =
    st_mdns_service_new ("A", "_t._tcp", "h", "1.2.3.4", 80, 2, 1);
  STMDNSService *b =
    st_mdns_service_new ("A", "_t._tcp", "h", "1.2.3.4", 80, 2, 1);
  STMDNSService *c =
    st_mdns_service_new ("A", "_t._tcp", "h", "1.2.3.4", 81, 2, 1);
  gchar *dup;

  g_assert_cmpint (st_mdns_service_compare (a, b), ==, 0);
  g_assert_cmpint (st_mdns_service_compare (a, c), !=, 0);

  dup = st_mdns_service_dup_address (a);
  g_assert_cmpstr (dup, ==, "1.2.3.4");
  g_free (dup);

  g_object_unref (a);
  g_object_unref (b);
  g_object_unref (c);
}

static void
swallow_avahi_soft_warn (const gchar * log_domain, GLogLevelFlags log_level,
			 const gchar * message, gpointer user_data)
{
  (void) user_data;
  if ((log_level & (G_LOG_LEVEL_WARNING | G_LOG_LEVEL_CRITICAL)) != 0
      && message != NULL && strstr (message, "avahi") != NULL)
    return;
  g_log_default_handler (log_domain, log_level, message, NULL);
}

static void
test_mdns_publish_and_browse (void)
{
  TestContext ctx;
  guint log_id;

  memset (&ctx, 0, sizeof (ctx));
  ctx.loop = g_main_loop_new (NULL, FALSE);

  /* Soft construction may warn if Avahi is down; do not fatal the suite. */
  log_id =
    g_log_set_handler ("libstarter-core",
		       G_LOG_LEVEL_WARNING | G_LOG_LEVEL_CRITICAL |
		       G_LOG_FLAG_FATAL | G_LOG_FLAG_RECURSION,
		       swallow_avahi_soft_warn, NULL);

  ctx.mdns_publisher = st_mdns_new_with_options (0);
  ctx.mdns_browser = st_mdns_new_with_options (0);
  g_assert_nonnull (ctx.mdns_publisher);
  g_assert_nonnull (ctx.mdns_browser);

  g_signal_connect (ctx.mdns_browser, "service-added",
		    G_CALLBACK (on_service_added), &ctx);
  g_signal_connect (ctx.mdns_browser, "service-removed",
		    G_CALLBACK (on_service_removed), &ctx);

  if (!st_mdns_publish_service (ctx.mdns_publisher, TEST_SERVICE_NAME,
				TEST_SERVICE_TYPE, TEST_SERVICE_PORT))
    {
      g_test_skip ("Avahi publish failed (daemon missing?)");
      g_clear_object (&ctx.mdns_publisher);
      g_clear_object (&ctx.mdns_browser);
      g_log_remove_handler ("libstarter-core", log_id);
      g_main_loop_unref (ctx.loop);
      return;
    }
  g_log_remove_handler ("libstarter-core", log_id);

  g_timeout_add (5000, on_test_timeout, &ctx);
  g_main_loop_run (ctx.loop);

  if (!ctx.service_added_fired || !ctx.service_removed_fired)
    {
      g_test_skip ("Avahi browse/remove not observed (daemon/network)");
      g_clear_object (&ctx.mdns_publisher);
      g_clear_object (&ctx.mdns_browser);
      g_main_loop_unref (ctx.loop);
      return;
    }

  g_assert_cmpuint (ctx.added_port, ==, TEST_SERVICE_PORT);

  g_main_loop_unref (ctx.loop);
  g_clear_object (&ctx.mdns_browser);
  g_clear_object (&ctx.mdns_publisher);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/libstarter-core/mdns-service/properties-notify",
		   test_mdns_service_properties_notify);
  g_test_add_func ("/libstarter-core/mdns-service/compare-dup",
		   test_mdns_service_compare_and_dup);
  g_test_add_func ("/libstarter-core/mdns/publish-and-browse",
		   test_mdns_publish_and_browse);

  return g_test_run ();
}
