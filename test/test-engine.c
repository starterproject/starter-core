/*
 * starter-core - test-engine.c
 *
 * Tests for the rules engine (variables / triggers).
 */

#include <string.h>

#include <glib.h>
#include <starter/error.h>
#include <starter/defs.h>
#include <starter/client.h>
#include <starter/server.h>
#include <starter/input.h>
#include <starter/output.h>
#include <starter/version.h>

#include "internals.h"

/* Provided by main.c in the daemon; define here for the test binary. */
VerboseLevel verbose_level = VERBOSE_LEVEL_NULL;

typedef struct
{
  Engine *engine;
  guint var_changed;
  guint rule_triggered;
  guint trigger_triggered;
  gchar *last_dest;
  gchar *last_describe;
} Fixture;

static void
on_var_changed (STVar * var, gpointer user_data)
{
  Fixture *f = user_data;

  (void) var;
  f->var_changed++;
}

static void
on_rule_triggered (const gchar * dest, const gchar * describe,
		   gpointer user_data)
{
  Fixture *f = user_data;

  f->rule_triggered++;
  g_free (f->last_dest);
  g_free (f->last_describe);
  f->last_dest = g_strdup (dest);
  f->last_describe = g_strdup (describe);
}

static void
on_trigger_triggered (const gchar * dest, const gchar * describe,
		      gpointer user_data)
{
  Fixture *f = user_data;

  f->trigger_triggered++;
  g_free (f->last_dest);
  g_free (f->last_describe);
  f->last_dest = g_strdup (dest);
  f->last_describe = g_strdup (describe);
}

static void
fixture_setup (Fixture * f, gconstpointer user_data)
{
  (void) user_data;

  f->engine =
    engine_new (g_ptr_array_new_full (0, (GDestroyNotify) lable_block_delete),
		g_ptr_array_new_full (0, (GDestroyNotify) trigger_delete));
  f->var_changed = 0;
  f->rule_triggered = 0;
  f->trigger_triggered = 0;
  f->last_dest = NULL;
  f->last_describe = NULL;
  f->engine->on_rule_triggered = on_rule_triggered;
  f->engine->on_rule_triggered_data = f;
  f->engine->on_trigger_triggered = on_trigger_triggered;
  f->engine->on_trigger_triggered_data = f;
}

static void
fixture_teardown (Fixture * f, gconstpointer user_data)
{
  (void) user_data;

  g_free (f->last_dest);
  g_free (f->last_describe);
  engine_delete (f->engine);
}

static STVar *
add_var (Fixture * f, const gchar * name, gdouble lit)
{
  Expr *e = expr_new_literal (lit);
  STVar *v = st_var_new (name, e);

  expr_unref (e);
  g_hash_table_insert (f->engine->variables, g_strdup (name), v);
  g_signal_connect (v, "changed", G_CALLBACK (on_var_changed), f);

  return v;
}

static void
test_var_set_skips_equal_expr (Fixture * f, gconstpointer user_data)
{
  STVar *v;
  Expr *a;
  Expr *b;

  (void) user_data;

  v = add_var (f, "x", 0);
  a = expr_new_literal (1);
  b = expr_new_literal (1);

  g_assert_true (st_var_set_value (v, a));
  g_assert_cmpuint (f->var_changed, ==, 1);

  /* Structurally equal, different object — must not emit again. */
  g_assert_false (st_var_set_value (v, b));
  g_assert_cmpuint (f->var_changed, ==, 1);

  expr_unref (a);
  expr_unref (b);
}

static void
test_trigger_continues_after_failed_assign (Fixture * f,
					    gconstpointer user_data)
{
  GPtrArray *ass;
  Trigger *tr;
  GError *error = NULL;
  GHashTable *empty_io;
  STVar *v_ok;
  Expr *cond;
  Expr *lit_fail;
  Expr *lit_ok;
  gdouble res = -1;

  (void) user_data;

  g_test_expect_message (ST_CORE_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
			 "*trigger assign failed*");

  v_ok = add_var (f, "ok", 0);
  cond = expr_new_literal (1);
  lit_fail = expr_new_literal (9);
  lit_ok = expr_new_literal (42);

  ass = g_ptr_array_new_full (0, (GDestroyNotify) assign_delete);
  g_ptr_array_add (ass, assign_new ("missing_target", lit_fail));
  g_ptr_array_add (ass, assign_new ("ok", lit_ok));

  tr = trigger_new (cond, ass);
  expr_unref (cond);
  expr_unref (lit_fail);
  expr_unref (lit_ok);

  empty_io = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  g_assert_false (trigger_apply
		  (tr, empty_io, empty_io, f->engine->variables, f->engine,
		   &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_UNDEFINED_IDENTIFIER);
  g_clear_error (&error);

  g_test_assert_expected_messages ();

  g_assert_true (expr_eval
		 (st_var_get_value (v_ok), empty_io, empty_io,
		  f->engine->variables, &res, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat (res, ==, 42.0);

  /* Second assign applied; first failed — one TriggerTriggered for "ok". */
  g_assert_cmpuint (f->trigger_triggered, ==, 1);
  g_assert_cmpstr (f->last_dest, ==, "ok");
  g_assert_true (g_str_has_prefix (f->last_describe, "TRIGGER WHEN"));

  trigger_delete (tr);
  g_hash_table_unref (empty_io);
}

static void
test_rule_triggered_callback (Fixture * f, gconstpointer user_data)
{
  GPtrArray *entries;
  LabelBlock *block;
  LabelEntry *entry;
  GHashTable *empty_io;
  STVar *v;
  Expr *cond;
  Expr *rval;
  Assign *ass;
  GError *error = NULL;
  gdouble res = -1;

  (void) user_data;

  v = add_var (f, "target", 0);
  cond = expr_new_literal (1);
  rval = expr_new_literal (7);
  ass = assign_new ("target", rval);
  entry = label_entry_new (cond, ass);
  expr_unref (cond);
  expr_unref (rval);

  entries = g_ptr_array_new_full (0, (GDestroyNotify) label_entry_delete);
  g_ptr_array_add (entries, entry);
  block = label_block_new (entries);

  empty_io = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  g_assert_true (label_block_apply
		 (block, empty_io, empty_io, f->engine->variables, f->engine,
		  &error));
  g_assert_no_error (error);

  g_assert_cmpuint (f->rule_triggered, ==, 1);
  g_assert_cmpuint (f->trigger_triggered, ==, 0);
  g_assert_cmpstr (f->last_dest, ==, "target");
  g_assert_true (g_str_has_prefix (f->last_describe, "SET "));
  g_assert_nonnull (strstr (f->last_describe, "WHEN"));

  g_assert_true (expr_eval
		 (st_var_get_value (v), empty_io, empty_io,
		  f->engine->variables, &res, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat (res, ==, 7.0);

  /* Second apply with same value: no emit. */
  g_assert_true (label_block_apply
		 (block, empty_io, empty_io, f->engine->variables, f->engine,
		  &error));
  g_assert_cmpuint (f->rule_triggered, ==, 1);

  lable_block_delete (block);
  g_hash_table_unref (empty_io);
}

static void
test_expr_equal_structural (void)
{
  Expr *a =
    expr_new_op ("+", expr_new_literal (1), expr_new_ref ("TIME:hour"));
  Expr *b =
    expr_new_op ("+", expr_new_literal (1), expr_new_ref ("TIME:hour"));
  Expr *c =
    expr_new_op ("+", expr_new_literal (2), expr_new_ref ("TIME:hour"));

  g_assert_true (expr_equal (a, b));
  g_assert_false (expr_equal (a, c));

  expr_unref (a);
  expr_unref (b);
  expr_unref (c);
}

static void
test_flag_expr_equal_and_ref (void)
{
  Expr *a = expr_new_flag ("Manual:x", ST_IO_FLAG_USR1);
  Expr *b = expr_new_flag ("Manual:x", ST_IO_FLAG_USR1);
  Expr *c = expr_new_flag ("Manual:x", ST_IO_FLAG_USR2);
  Expr *d = expr_new_flag ("Manual:y", ST_IO_FLAG_USR1);
  Expr *mo = expr_new_flag ("Lamp:sw", ST_IO_FLAG_MANUAL_OVERRIDE);
  g_autoptr (GString) s = g_string_new ("");

  g_assert_true (expr_equal (a, b));
  g_assert_false (expr_equal (a, c));
  g_assert_false (expr_equal (a, d));
  g_assert_true (expr_have_ref_to (a, "Manual:x", NULL));
  g_assert_false (expr_have_ref_to (a, "Manual:y", NULL));
  g_assert_cmpstr (expr_describe (a, s), ==, "Manual:x FLAG USR1");
  g_assert_cmpstr (expr_describe (mo, s), ==, "Lamp:sw FLAG MANUAL_OVERRIDE");
  g_assert_true (st_io_flag_bit_is_usr (ST_IO_FLAG_USR1));
  g_assert_false (st_io_flag_bit_is_usr (ST_IO_FLAG_MANUAL_OVERRIDE));
  g_assert_true (st_io_flag_bit_is_writable (ST_IO_FLAG_USR1));
  g_assert_true (st_io_flag_bit_is_writable (ST_IO_FLAG_SOFTWARE_OVERRIDE));
  g_assert_false (st_io_flag_bit_is_writable (ST_IO_FLAG_MANUAL_OVERRIDE));
  g_assert_false (st_io_flag_bit_is_writable (ST_IO_FLAG_NO_HISTORY));

  expr_unref (a);
  expr_unref (b);
  expr_unref (c);
  expr_unref (d);
  expr_unref (mo);
}

typedef struct
{
  GMutex lock;
  GCond cond;
  gboolean ready;
  gboolean failed;
  guint16 port;
  gchar *fail_msg;
  GMainLoop *loop;
  STServer *server;
} IoServerThread;

typedef struct
{
  GThread *thread;
  IoServerThread *st;
  STClient *client;
  GHashTable *inputs;
  GHashTable *outputs;
} IoPeer;

static gpointer
io_server_thread_fn (gpointer data)
{
  IoServerThread *st = data;
  GMainContext *ctx;
  GPtrArray *ins;
  GPtrArray *outs;
  STVersion ver = { 1, 0, 0 };
  GError *err = NULL;

  ctx = g_main_context_new ();
  g_main_context_push_thread_default (ctx);
  st->loop = g_main_loop_new (ctx, FALSE);

  ins = g_ptr_array_new_with_free_func (g_object_unref);
  outs = g_ptr_array_new_with_free_func (g_object_unref);
  g_ptr_array_add (ins,
		   st_input_new ("Peer:in", "in", ST_UNIT_NULL, 0, 100, 1, 42,
				 0, NULL));
  g_ptr_array_add (outs,
		   st_output_new ("Peer:out", "out", ST_UNIT_NULL, 0, 100, 1,
				  7, 0, NULL));
  g_ptr_array_add (outs,
		   st_output_new ("Peer:out2", "out2", ST_UNIT_NULL, 0, 100,
				  1, 3, 0, NULL));

  st->server = st_server_new ("ST:EngineIo", &ver, ins, outs);
  g_ptr_array_unref (ins);
  g_ptr_array_unref (outs);

  if (st->server == NULL || !st_server_start (st->server, 0, &err))
    {
      g_mutex_lock (&st->lock);
      st->failed = TRUE;
      st->fail_msg = g_strdup (err ? err->message : "st_server_start failed");
      g_clear_error (&err);
      st->ready = TRUE;
      g_cond_signal (&st->cond);
      g_mutex_unlock (&st->lock);
      g_main_context_pop_thread_default (ctx);
      g_main_loop_unref (st->loop);
      st->loop = NULL;
      g_main_context_unref (ctx);
      return NULL;
    }

  st->port = st_server_get_port (st->server);

  g_mutex_lock (&st->lock);
  st->ready = TRUE;
  g_cond_signal (&st->cond);
  g_mutex_unlock (&st->lock);

  g_main_loop_run (st->loop);

  g_clear_object (&st->server);
  g_main_context_pop_thread_default (ctx);
  g_main_loop_unref (st->loop);
  st->loop = NULL;
  g_main_context_unref (ctx);
  return NULL;
}

static void
io_peer_clear (IoPeer * io)
{
  if (io->inputs)
    g_hash_table_unref (io->inputs);
  if (io->outputs)
    g_hash_table_unref (io->outputs);
  g_clear_object (&io->client);

  if (io->st)
    {
      if (io->st->loop)
	g_main_loop_quit (io->st->loop);
      if (io->thread)
	g_thread_join (io->thread);
      g_mutex_clear (&io->st->lock);
      g_cond_clear (&io->st->cond);
      g_free (io->st->fail_msg);
      g_free (io->st);
    }

  memset (io, 0, sizeof (*io));
}

/* STServer on a worker thread (own GMainContext) + STClient maps. */
static gboolean
io_peer_start (IoPeer * io, GError ** error)
{
  ClientInputMap *im;
  ClientOutputMap *om;
  const GPtrArray *c_in;
  const GPtrArray *c_out;

  memset (io, 0, sizeof (*io));
  io->st = g_new0 (IoServerThread, 1);
  g_mutex_init (&io->st->lock);
  g_cond_init (&io->st->cond);

  io->thread = g_thread_new ("itest-io-server", io_server_thread_fn, io->st);

  g_mutex_lock (&io->st->lock);
  while (!io->st->ready)
    g_cond_wait (&io->st->cond, &io->st->lock);
  g_mutex_unlock (&io->st->lock);

  if (io->st->failed || io->st->port == 0)
    {
      g_set_error (error, ST_ERROR, ST_ERROR_SYSTEM, "%s",
		   io->st->fail_msg ? io->st->
		   fail_msg : "server thread failed");
      io_peer_clear (io);
      return FALSE;
    }

  io->client = st_client_new ();
  if (!st_client_start (io->client, "127.0.0.1", io->st->port, error))
    {
      io_peer_clear (io);
      return FALSE;
    }

  c_in = st_client_get_inputs (io->client);
  c_out = st_client_get_outputs (io->client);
  g_assert_cmpuint (c_in->len, >=, 1);
  g_assert_cmpuint (c_out->len, >=, 2);

  io->inputs =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  io->outputs =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  im = g_malloc0 (sizeof (*im));
  im->client = io->client;
  im->index = 0;
  g_hash_table_insert (io->inputs, g_strdup ("Peer:in"), im);

  om = g_malloc0 (sizeof (*om));
  om->client = io->client;
  om->index = 0;
  g_hash_table_insert (io->outputs, g_strdup ("Peer:out"), om);

  om = g_malloc0 (sizeof (*om));
  om->client = io->client;
  om->index = 1;
  g_hash_table_insert (io->outputs, g_strdup ("Peer:out2"), om);

  return TRUE;
}

static void
test_expr_cyclic_var_alias (Fixture * f, gconstpointer user_data)
{
  STVar *va;
  STVar *vb;
  Expr *ref_b;
  Expr *ref_a;
  GHashTable *empty_io;
  GError *error = NULL;
  gdouble res = -1;

  (void) user_data;

  va = add_var (f, "a", 0);
  vb = add_var (f, "b", 0);
  ref_b = expr_new_ref ("b");
  ref_a = expr_new_ref ("a");
  g_assert_true (st_var_set_value (va, ref_b));
  g_assert_true (st_var_set_value (vb, ref_a));
  expr_unref (ref_a);
  expr_unref (ref_b);

  empty_io = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  g_assert_false (expr_eval
		  (st_var_get_value (va), empty_io, empty_io,
		   f->engine->variables, &res, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_CYCLIC_REFERENCE);
  g_clear_error (&error);

  /* have_ref_to must terminate on alias rings. */
  g_assert_true (expr_have_ref_to
		 (st_var_get_value (va), "b", f->engine->variables));
  g_assert_true (expr_have_ref_to
		 (st_var_get_value (va), "a", f->engine->variables));
  g_assert_false (expr_have_ref_to
		  (st_var_get_value (va), "missing", f->engine->variables));

  g_hash_table_unref (empty_io);
}

static void
test_expr_var_depth_cap (Fixture * f, gconstpointer user_data)
{
  GHashTable *empty_io;
  GError *error = NULL;
  gdouble res = -1;
  STVar *prev;
  STVar *leaf;
  gchar *name;
  gint i;

  (void) user_data;

  leaf = add_var (f, "d0", 1.0);
  prev = leaf;
  for (i = 1; i <= 70; i++)
    {
      STVar *v;
      Expr *ref;
      gchar *prev_name;

      name = g_strdup_printf ("d%d", i);
      prev_name = g_strdup_printf ("d%d", i - 1);
      v = add_var (f, name, 0);
      ref = expr_new_ref (prev_name);
      g_assert_true (st_var_set_value (v, ref));
      expr_unref (ref);
      g_free (name);
      g_free (prev_name);
      prev = v;
    }

  empty_io = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  g_assert_false (expr_eval
		  (st_var_get_value (prev), empty_io, empty_io,
		   f->engine->variables, &res, &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_EXPR_DEPTH);
  g_clear_error (&error);
  g_hash_table_unref (empty_io);
}

/*
 * Input/Output are numeric leaves in expr_eval — unlike VAR aliases they must
 * not recurse. Also cover VAR→I/O chains, FLAG, and crossed output assigns.
 */
static void
test_expr_io_leaf_and_var_chain (Fixture * f, gconstpointer user_data)
{
  IoPeer io;
  GError *error = NULL;
  gdouble res = -1;
  STVar *alias;
  Expr *ref_in;
  Expr *ref_alias;
  Expr *flag;
  Assign *ass;
  gboolean did_apply = FALSE;

  (void) user_data;

  if (!io_peer_start (&io, &error))
    {
      g_test_message ("io_peer_start failed: %s",
		      error ? error->message : "(null)");
      g_assert_no_error (error);
      g_assert_not_reached ();
    }

  /* Direct I/O refs evaluate once to the live value. */
  {
    Expr *e = expr_new_ref ("Peer:in");

    g_assert_true (expr_eval
		   (e, io.inputs, io.outputs, f->engine->variables, &res,
		    &error));
    g_assert_no_error (error);
    g_assert_cmpfloat (res, ==, 42.0);
    expr_unref (e);

    e = expr_new_ref ("Peer:out");
    g_assert_true (expr_eval
		   (e, io.inputs, io.outputs, f->engine->variables, &res,
		    &error));
    g_assert_no_error (error);
    g_assert_cmpfloat (res, ==, 7.0);
    expr_unref (e);
  }

  /* VAR alias → Input: finite chase, no cycle. */
  alias = add_var (f, "via_in", 0);
  ref_in = expr_new_ref ("Peer:in");
  g_assert_true (st_var_set_value (alias, ref_in));
  expr_unref (ref_in);
  g_assert_true (expr_eval
		 (st_var_get_value (alias), io.inputs, io.outputs,
		  f->engine->variables, &res, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat (res, ==, 42.0);

  /* Two-hop VAR → VAR → Input. */
  {
    STVar *hop = add_var (f, "hop", 0);

    ref_alias = expr_new_ref ("via_in");
    g_assert_true (st_var_set_value (hop, ref_alias));
    expr_unref (ref_alias);
    g_assert_true (expr_eval
		   (st_var_get_value (hop), io.inputs, io.outputs,
		    f->engine->variables, &res, &error));
    g_assert_no_error (error);
    g_assert_cmpfloat (res, ==, 42.0);
  }

  /* have_ref_to: I/O names are matched by identity; no chase into values. */
  g_assert_true (expr_have_ref_to
		 (st_var_get_value (alias), "Peer:in", f->engine->variables));
  g_assert_false (expr_have_ref_to
		  (st_var_get_value (alias), "Peer:out",
		   f->engine->variables));

  /* FLAG on input/output: leaf (flags bitmask), no recursion. */
  flag = expr_new_flag ("Peer:in", ST_IO_FLAG_USR1);
  g_assert_true (expr_eval
		 (flag, io.inputs, io.outputs, f->engine->variables, &res,
		  &error));
  g_assert_no_error (error);
  expr_unref (flag);

  flag = expr_new_flag ("Peer:out", ST_IO_FLAG_USR1);
  g_assert_true (expr_eval
		 (flag, io.inputs, io.outputs, f->engine->variables, &res,
		  &error));
  g_assert_no_error (error);
  expr_unref (flag);

  /* Crossed outputs: Out := Out2 and Out2 := Out (numeric). Finite. */
  {
    Expr *e = expr_new_ref ("Peer:out2");

    ass = assign_new ("Peer:out", e);
    expr_unref (e);
    g_assert_true (assign_apply
		   (ass, io.inputs, io.outputs, f->engine->variables,
		    &did_apply, &error));
    g_assert_no_error (error);
    assign_delete (ass);

    e = expr_new_ref ("Peer:out");
    ass = assign_new ("Peer:out2", e);
    expr_unref (e);
    did_apply = FALSE;
    g_assert_true (assign_apply
		   (ass, io.inputs, io.outputs, f->engine->variables,
		    &did_apply, &error));
    g_assert_no_error (error);
    assign_delete (ass);

    /* Re-apply — must not blow the stack. */
    e = expr_new_ref ("Peer:out2");
    ass = assign_new ("Peer:out", e);
    expr_unref (e);
    g_assert_true (assign_apply
		   (ass, io.inputs, io.outputs, f->engine->variables,
		    &did_apply, &error));
    g_assert_no_error (error);
    assign_delete (ass);
  }

  /* Values may lag on the client cache; the point is no stack blow-up. */
  (void) st_client_get_outputs (io.client);

  /* VAR ring still detected even when I/O maps are present. */
  {
    STVar *va = add_var (f, "ca", 0);
    STVar *vb = add_var (f, "cb", 0);
    Expr *rb = expr_new_ref ("cb");
    Expr *ra = expr_new_ref ("ca");

    g_assert_true (st_var_set_value (va, rb));
    g_assert_true (st_var_set_value (vb, ra));
    expr_unref (ra);
    expr_unref (rb);
    g_assert_false (expr_eval
		    (st_var_get_value (va), io.inputs, io.outputs,
		     f->engine->variables, &res, &error));
    g_assert_error (error, ST_ERROR, ST_ERROR_CYCLIC_REFERENCE);
    g_clear_error (&error);
  }

  io_peer_clear (&io);
}

static void
test_eval_freezes_without_mutating_ast (Fixture * f, gconstpointer user_data)
{
  GPtrArray *args;
  Expr *ref;
  Expr *eval;
  Expr *lit;
  STVar *v;
  gdouble res = 0;
  GError *error = NULL;
  GHashTable *empty;

  (void) user_data;

  empty = g_hash_table_new (g_str_hash, g_str_equal);
  v = add_var (f, "src", 10);

  args = g_ptr_array_new_with_free_func ((GDestroyNotify) expr_unref);
  ref = expr_new_ref ("src");
  g_ptr_array_add (args, ref);
  eval = expr_new_func_eval (args);
  g_ptr_array_unref (args);

  g_assert_true (expr_eval
		 (eval, empty, empty, f->engine->variables, &res, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat (res, ==, 10);

  /* Binding still a REF; freeze lives on EVAL cache, not by rewriting args. */
  g_assert_cmpint (((Expr *) eval->data.func.args->pdata[0])->type, ==,
		   EXPR_TYPE_REF);

  lit = expr_new_literal (99);
  g_assert_true (st_var_set_value (v, lit));
  expr_unref (lit);

  g_assert_true (expr_eval
		 (eval, empty, empty, f->engine->variables, &res, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat (res, ==, 10);

  expr_unref (eval);
  g_hash_table_unref (empty);
}

static void
test_changed_edge_uses_cache (Fixture * f, gconstpointer user_data)
{
  GPtrArray *args;
  Expr *ref;
  Expr *changed;
  Expr *lit;
  STVar *v;
  gdouble res = 0;
  GError *error = NULL;
  GHashTable *empty;

  (void) user_data;

  empty = g_hash_table_new (g_str_hash, g_str_equal);
  v = add_var (f, "probe", 1);

  args = g_ptr_array_new_with_free_func ((GDestroyNotify) expr_unref);
  ref = expr_new_ref ("probe");
  g_ptr_array_add (args, ref);
  changed = expr_new_func_changed (args);
  g_ptr_array_unref (args);

  g_assert_cmpuint (changed->data.func.args->len, ==, 1);

  g_assert_true (expr_eval
		 (changed, empty, empty, f->engine->variables, &res, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat (res, ==, 1);

  g_assert_true (expr_eval
		 (changed, empty, empty, f->engine->variables, &res, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat (res, ==, 0);

  lit = expr_new_literal (2);
  g_assert_true (st_var_set_value (v, lit));
  expr_unref (lit);

  g_assert_true (expr_eval
		 (changed, empty, empty, f->engine->variables, &res, &error));
  g_assert_no_error (error);
  g_assert_cmpfloat (res, ==, 1);

  expr_unref (changed);
  g_hash_table_unref (empty);
}

static void
test_flag_write_non_usr_skipped (Fixture * f, gconstpointer user_data)
{
  Assign *ass;
  Expr *rval;
  GHashTable *empty_io;
  GError *error = NULL;
  gboolean did_apply = TRUE;

  (void) user_data;

  g_test_expect_message (ST_CORE_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
			 "*refusing to set non-writable flag*");

  rval = expr_new_literal (1);
  ass = assign_new_flag ("Lamp:sw", ST_IO_FLAG_MANUAL_OVERRIDE, rval);
  expr_unref (rval);

  empty_io = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  g_assert_true (assign_apply
		 (ass, empty_io, empty_io, f->engine->variables, &did_apply,
		  &error));
  g_assert_no_error (error);
  g_assert_false (did_apply);
  g_test_assert_expected_messages ();

  assign_delete (ass);

  /* SOFTWARE_OVERRIDE is writable: gate passes, then missing I/O errors. */
  did_apply = TRUE;
  rval = expr_new_literal (1);
  ass = assign_new_flag ("Lamp:sw", ST_IO_FLAG_SOFTWARE_OVERRIDE, rval);
  expr_unref (rval);
  g_assert_false (assign_apply
		  (ass, empty_io, empty_io, f->engine->variables, &did_apply,
		   &error));
  g_assert_error (error, ST_ERROR, ST_ERROR_UNDEFINED_IDENTIFIER);
  g_clear_error (&error);
  g_assert_false (did_apply);

  assign_delete (ass);
  g_hash_table_unref (empty_io);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add ("/starter-core/engine/var-set-skips-equal", Fixture, NULL,
	      fixture_setup, test_var_set_skips_equal_expr, fixture_teardown);
  g_test_add ("/starter-core/engine/trigger-continues-on-fail", Fixture, NULL,
	      fixture_setup, test_trigger_continues_after_failed_assign,
	      fixture_teardown);
  g_test_add ("/starter-core/engine/rule-triggered-callback", Fixture, NULL,
	      fixture_setup, test_rule_triggered_callback, fixture_teardown);
  g_test_add_func ("/starter-core/engine/expr-equal",
		   test_expr_equal_structural);
  g_test_add_func ("/starter-core/engine/flag-expr",
		   test_flag_expr_equal_and_ref);
  g_test_add ("/starter-core/engine/var-depth-cap", Fixture, NULL,
	      fixture_setup, test_expr_var_depth_cap, fixture_teardown);
  g_test_add ("/starter-core/engine/cyclic-var-alias", Fixture, NULL,
	      fixture_setup, test_expr_cyclic_var_alias, fixture_teardown);
  g_test_add ("/starter-core/engine/io-leaf-and-var-chain", Fixture, NULL,
	      fixture_setup, test_expr_io_leaf_and_var_chain,
	      fixture_teardown);
  g_test_add ("/starter-core/engine/flag-write-non-usr-skipped", Fixture,
	      NULL, fixture_setup, test_flag_write_non_usr_skipped,
	      fixture_teardown);
  g_test_add ("/starter-core/engine/eval-freezes-without-mutating-ast",
	      Fixture, NULL, fixture_setup,
	      test_eval_freezes_without_mutating_ast, fixture_teardown);
  g_test_add ("/starter-core/engine/changed-edge-uses-cache", Fixture, NULL,
	      fixture_setup, test_changed_edge_uses_cache, fixture_teardown);

  return g_test_run ();
}
