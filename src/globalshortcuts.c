/*
 * Copyright © 2026 Andrew Hexen
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library. If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * org.freedesktop.impl.portal.GlobalShortcuts for Cinnamon.
 *
 * An application binds shortcuts (an id, a description and maybe a preferred
 * key combination); the first time, the user confirms or changes the keys in
 * a dialog, and the choice is remembered per application. The keys are
 * grabbed through Cinnamon's org.cinnamon.PortalHandlers (GrabShortcuts),
 * which only takes grabs from this portal, and pressing one is reported back
 * as ShortcutActivated, which becomes the Activated signal.
 *
 * Keys are kept as GTK accelerators ("<Control><Shift>h"), which Muffin's
 * keybindings parse as well. Releasing the keys is reported by Cinnamon
 * (ShortcutDeactivated, which becomes Deactivated) where it says so
 * (ReportsRelease); an older Cinnamon only reports the press, and then the
 * release is reported right after it, so an application that waits for the
 * release (push to talk) isn't left thinking the keys are held forever.
 *
 * Keys Cinnamon couldn't grab (another shortcut has them) don't count as
 * bound: the dialog asks for other keys, and the application gets no
 * trigger description for them.
 */

#include "config.h"

#include <errno.h>
#include <string.h>

#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>

#include "xdg-desktop-portal-dbus.h"
#include "common-dbus.h"

#include "globalshortcuts.h"
#include "externalwindow.h"
#include "request.h"
#include "session.h"
#include "utils.h"

#define SHORTCUTS_FILE_DIR "xdg-desktop-portal-xapp"
#define SHORTCUTS_FILE_NAME "global-shortcuts.conf"
#define NO_APP_ID_GROUP "(no app id)"

typedef struct
{
  char *id;
  char *description;
  char *accelerator;   /* GTK accelerator, "" when the shortcut has no keys */
  char *preferred;     /* the keys the application asked for, NULL if unknown */
  gboolean taken;      /* Cinnamon couldn't grab the keys (in use or not valid) */
  gboolean refused_here; /* taken, found by the open dialog's own grab */
} Shortcut;

typedef struct _GlobalShortcutsDialog GlobalShortcutsDialog;
typedef struct _GrabData GrabData;

typedef struct _GlobalShortcutsSession
{
  Session parent;

  char *app_id;
  GPtrArray *shortcuts;   /* Shortcut, in the application's order */

  GlobalShortcutsDialog *dialog;

  /* Whether Cinnamon is known to hold the keys of @shortcuts */
  gboolean keys_grabbed;

  /* Shortcuts reported pressed and not released yet: ID -> timestamp */
  GHashTable *held;

  /* The keys last given to Cinnamon: ID -> accelerator */
  GHashTable *grabbed_keys;

  /* The newest BindShortcuts whose keys are being tried, or NULL */
  GrabData *pending_bind;

  /* A grab Cinnamon didn't answer is tried again (see GRAB_RETRIES) */
  guint grab_retry_id;
  guint grab_retries;
} GlobalShortcutsSession;

typedef struct _GlobalShortcutsSessionClass
{
  SessionClass parent_class;
} GlobalShortcutsSessionClass;

/* An open confirmation dialog: for BindShortcuts (with a request and the
 * invocation to answer) or for ConfigureShortcuts (neither) */
struct _GlobalShortcutsDialog
{
  GlobalShortcutsSession *session;
  GPtrArray *shortcuts;   /* the keys being edited, applied on Allow */

  Request *request;
  GDBusMethodInvocation *invocation;

  GtkWidget *window;
  GtkWidget *fake_parent;
  ExternalWindow *external_parent;
  GtkWidget *grid;        /* the shortcuts and their key buttons */
  GtkWidget *taken_label; /* shown when keys can't be used */
  GtkWidget *error_label; /* shown when Cinnamon didn't answer */
  GPtrArray *buttons;     /* GtkButton per shortcut */
  int capturing;          /* shortcut whose keys are being typed, or -1 */

  GrabData *grab;         /* the keys being tried in Cinnamon, or NULL */
};

static GDBusConnection *impl_connection;
static XdpImplGlobalShortcuts *impl;
static OrgCinnamonPortalHandlers *portal_handlers;
static GCancellable *portal_handlers_cancellable;
static GHashTable *sessions;   /* session handle -> GlobalShortcutsSession */

GType global_shortcuts_session_get_type (void);
G_DEFINE_TYPE (GlobalShortcutsSession, global_shortcuts_session, session_get_type ())

/* ---- Shortcuts ---- */

static Shortcut *
shortcut_new (const char *id,
              const char *description,
              const char *accelerator)
{
  Shortcut *shortcut = g_new0 (Shortcut, 1);

  shortcut->id = g_strdup (id);
  shortcut->description = g_strdup (description ? description : "");
  shortcut->accelerator = g_strdup (accelerator ? accelerator : "");

  return shortcut;
}

static void
shortcut_free (Shortcut *shortcut)
{
  g_free (shortcut->id);
  g_free (shortcut->description);
  g_free (shortcut->accelerator);
  g_free (shortcut->preferred);
  g_free (shortcut);
}

static GPtrArray *
shortcuts_copy (GPtrArray *shortcuts)
{
  GPtrArray *copy = g_ptr_array_new_with_free_func ((GDestroyNotify) shortcut_free);

  for (guint i = 0; i < shortcuts->len; i++)
    {
      Shortcut *shortcut = g_ptr_array_index (shortcuts, i);
      Shortcut *shortcut_copy = shortcut_new (shortcut->id,
                                              shortcut->description,
                                              shortcut->accelerator);

      shortcut_copy->preferred = g_strdup (shortcut->preferred);
      shortcut_copy->taken = shortcut->taken;
      g_ptr_array_add (copy, shortcut_copy);
    }

  return copy;
}

/* A GTK accelerator from key and modifiers, in the "<Control><Shift>h" form
 * both GTK and Muffin parse */
static char *
accelerator_from_key (guint keyval,
                      GdkModifierType mods)
{
  GString *accelerator = g_string_new (NULL);
  const char *name;

  if (mods & GDK_CONTROL_MASK)
    g_string_append (accelerator, "<Control>");
  if (mods & GDK_SHIFT_MASK)
    g_string_append (accelerator, "<Shift>");
  if (mods & GDK_MOD1_MASK)
    g_string_append (accelerator, "<Alt>");
  if (mods & (GDK_SUPER_MASK | GDK_MOD4_MASK))
    g_string_append (accelerator, "<Super>");

  name = gdk_keyval_name (keyval);
  if (!name)
    {
      g_string_free (accelerator, TRUE);
      return g_strdup ("");
    }
  g_string_append (accelerator, name);

  return g_string_free (accelerator, FALSE);
}

/* The XDG shortcuts form ("CTRL+SHIFT+h": modifiers CTRL, ALT, SHIFT, NUM,
 * LOGO, then an XKB keysym name) as a GTK accelerator, or "" */
static char *
accelerator_from_trigger (const char *trigger)
{
  g_auto(GStrv) parts = NULL;
  GdkModifierType mods = 0;
  guint keyval = 0;
  guint n;

  if (!trigger || !*trigger)
    return g_strdup ("");

  parts = g_strsplit (trigger, "+", -1);
  n = g_strv_length (parts);

  /* a trailing "+" is the plus key itself */
  if (n >= 2 && parts[n - 1][0] == '\0')
    {
      g_free (parts[n - 1]);
      parts[n - 1] = NULL;
      n--;
      g_free (parts[n - 1]);
      parts[n - 1] = g_strdup ("plus");
    }

  for (guint i = 0; i + 1 < n; i++)
    {
      if (g_ascii_strcasecmp (parts[i], "CTRL") == 0 ||
          g_ascii_strcasecmp (parts[i], "CONTROL") == 0)
        mods |= GDK_CONTROL_MASK;
      else if (g_ascii_strcasecmp (parts[i], "ALT") == 0)
        mods |= GDK_MOD1_MASK;
      else if (g_ascii_strcasecmp (parts[i], "SHIFT") == 0)
        mods |= GDK_SHIFT_MASK;
      else if (g_ascii_strcasecmp (parts[i], "LOGO") == 0 ||
               g_ascii_strcasecmp (parts[i], "SUPER") == 0)
        mods |= GDK_SUPER_MASK;
      else if (g_ascii_strcasecmp (parts[i], "NUM") == 0)
        ; /* Num Lock isn't a shortcut modifier here */
      else
        return g_strdup ("");
    }

  if (n > 0)
    {
      keyval = gdk_keyval_from_name (parts[n - 1]);
      if (keyval == GDK_KEY_VoidSymbol || keyval == 0)
        {
          g_autofree char *lower = g_ascii_strdown (parts[n - 1], -1);
          keyval = gdk_keyval_from_name (lower);
        }
    }

  if (keyval == GDK_KEY_VoidSymbol || keyval == 0)
    return g_strdup ("");

  return accelerator_from_key (gdk_keyval_to_lower (keyval), mods);
}

/* What the user reads for an accelerator, such as "Ctrl+Shift+H" */
static char *
accelerator_label (const char *accelerator)
{
  guint keyval = 0;
  GdkModifierType mods = 0;

  if (!accelerator || !*accelerator)
    return g_strdup ("");

  gtk_accelerator_parse (accelerator, &keyval, &mods);
  if (keyval == 0)
    return g_strdup ("");

  return gtk_accelerator_get_label (keyval, mods);
}

/* @grabbed: whether Cinnamon is known to hold the keys; if not, none of
 * them triggers anything yet */
static GVariant *
shortcuts_to_variant (GPtrArray *shortcuts,
                      gboolean   grabbed)
{
  GVariantBuilder builder;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(sa{sv})"));
  for (guint i = 0; i < shortcuts->len; i++)
    {
      Shortcut *shortcut = g_ptr_array_index (shortcuts, i);
      /* Keys Cinnamon couldn't grab don't trigger the shortcut */
      g_autofree char *label = (shortcut->taken || !grabbed) ? g_strdup ("") :
                               accelerator_label (shortcut->accelerator);
      GVariantBuilder props;

      g_variant_builder_init (&props, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add (&props, "{sv}", "description",
                             g_variant_new_string (shortcut->description));
      g_variant_builder_add (&props, "{sv}", "trigger_description",
                             g_variant_new_string (label));
      g_variant_builder_add (&builder, "(sa{sv})", shortcut->id, &props);
    }

  return g_variant_builder_end (&builder);
}

/* ---- The remembered keys, per application ---- */

static char *
shortcuts_file_path (void)
{
  return g_build_filename (g_get_user_config_dir (),
                           SHORTCUTS_FILE_DIR, SHORTCUTS_FILE_NAME, NULL);
}

static const char *
app_group (const char *app_id)
{
  return (app_id && *app_id) ? app_id : NO_APP_ID_GROUP;
}

/* The keys each shortcut asked for when the user chose its keys */
static char *
app_preferred_group (const char *app_id)
{
  return g_strconcat (app_group (app_id), " (asked for)", NULL);
}

/* A shortcut ID as a key of the file. IDs are the application's and can
 * hold anything; what a key can't hold ("=", "[", "]", line breaks, spaces
 * at either end, "#" at the start) is written as %XX, and so is "%". Other
 * IDs stay as they are, so files written before read the same. */
static char *
shortcut_file_key (const char *id)
{
  GString *key = g_string_new (NULL);
  gsize len = strlen (id);

  for (gsize i = 0; i < len; i++)
    {
      guchar c = id[i];

      if (c == '=' || c == '[' || c == ']' || c == '%' || c < 0x20 ||
          c == 0x7f || (c == '#' && i == 0) ||
          (c == ' ' && (i == 0 || i == len - 1)))
        g_string_append_printf (key, "%%%02X", c);
      else
        g_string_append_c (key, c);
    }

  if (key->len == 0)
    g_string_append (key, "%00");

  return g_string_free (key, FALSE);
}

/* The key older builds (before IDs were escaped) wrote for @id, which then
 * differs from @key, or NULL. Not when @id holds "%XX": the new key of
 * another ID looks like that, and that ID's row must not be taken. */
static const char *
legacy_file_key (const char *id,
                 const char *key)
{
  if (strcmp (id, key) == 0)
    return NULL;

  for (const char *p = strchr (id, '%'); p; p = strchr (p + 1, '%'))
    {
      if (g_ascii_isxdigit (p[1]) && g_ascii_isxdigit (p[2]))
        return NULL;
    }

  return id;
}

/* The file, or an empty one; @out_unreadable says whether a file is there
 * but couldn't be read (it is then kept rather than written over) */
static GKeyFile *
load_shortcuts_file (gboolean *out_unreadable)
{
  g_autofree char *path = shortcuts_file_path ();
  g_autoptr(GError) error = NULL;
  GKeyFile *key_file = g_key_file_new ();
  gboolean unreadable = FALSE;

  if (!g_key_file_load_from_file (key_file, path, G_KEY_FILE_KEEP_COMMENTS, &error) &&
      !g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
    {
      g_warning ("Failed to read the global shortcuts from %s: %s",
                 path, error->message);
      unreadable = TRUE;
    }

  if (out_unreadable)
    *out_unreadable = unreadable;

  return key_file;
}

static void
save_shortcuts (const char *app_id,
                GPtrArray *shortcuts)
{
  gboolean unreadable;
  g_autoptr(GKeyFile) key_file = load_shortcuts_file (&unreadable);
  g_autofree char *path = shortcuts_file_path ();
  g_autofree char *dir = g_path_get_dirname (path);
  g_autofree char *preferred_group = app_preferred_group (app_id);
  g_autoptr(GError) error = NULL;

  for (guint i = 0; i < shortcuts->len; i++)
    {
      Shortcut *shortcut = g_ptr_array_index (shortcuts, i);
      g_autofree char *key = shortcut_file_key (shortcut->id);

      const char *legacy_key = legacy_file_key (shortcut->id, key);

      /* The row of an older build is replaced by the escaped one */
      if (legacy_key)
        {
          g_key_file_remove_key (key_file, app_group (app_id), legacy_key, NULL);
          g_key_file_remove_key (key_file, preferred_group, legacy_key, NULL);
        }

      g_key_file_set_string (key_file, app_group (app_id),
                             key, shortcut->accelerator);
      if (shortcut->preferred)
        g_key_file_set_string (key_file, preferred_group,
                               key, shortcut->preferred);
    }

  g_mkdir_with_parents (dir, 0700);

  /* Keep a file that couldn't be read (the user's other applications' keys)
   * next to the new one instead of losing it */
  if (unreadable)
    {
      g_autoptr(GDateTime) now = g_date_time_new_now_local ();
      g_autofree char *stamp = g_date_time_format (now, "%Y%m%d-%H%M%S");
      g_autofree char *backup = g_strdup_printf ("%s.broken-%s", path, stamp);

      /* A name of its own, so an earlier copy isn't written over */
      for (int i = 1; g_file_test (backup, G_FILE_TEST_EXISTS); i++)
        {
          g_free (backup);
          backup = g_strdup_printf ("%s.broken-%s-%d", path, stamp, i);
        }

      if (g_rename (path, backup) != 0)
        {
          int saved_errno = errno;

          g_warning ("Failed to keep the unreadable global shortcuts file as %s (%s); "
                     "not saving the shortcuts over it",
                     backup, g_strerror (saved_errno));
          return;
        }

      g_warning ("Kept the unreadable global shortcuts file as %s", backup);
    }
  if (!g_key_file_save_to_file (key_file, path, &error))
    g_warning ("Failed to save the global shortcuts: %s", error->message);
}

/* ---- Grabbing the keys in Cinnamon ---- */

/* How often a grab Cinnamon didn't answer is tried again, and how long
 * apart */
#define GRAB_RETRIES 3
#define GRAB_RETRY_SECONDS 2

typedef enum
{
  GRAB_OK,           /* grabbed; the keys in use are marked taken */
  GRAB_KEYS_TAKEN,   /* grabbed except for keys in use (or not valid) */
  GRAB_CALL_FAILED,  /* no answer from Cinnamon: nothing is known */
} GrabResult;

static void dialog_grab_done (GlobalShortcutsDialog *dialog,
                              GrabResult             result);
static void dialog_open (GlobalShortcutsSession *session,
                         GPtrArray *shortcuts,
                         Request *request,
                         GDBusMethodInvocation *invocation,
                         const char *parent_window);

struct _GrabData
{
  GlobalShortcutsSession *session;
  GPtrArray *shortcuts;                /* the keys grabbed */
  GDBusMethodInvocation *invocation;   /* BindShortcuts to answer, or NULL */
  gboolean changed;                    /* emit ShortcutsChanged */
  GlobalShortcutsDialog *dialog;       /* tries these keys, or NULL */
  gboolean skip_refused;               /* leave out keys the dialog's grab
                                        * already found taken */

  /* BindShortcuts with keys chosen before: they become the session's once
   * grabbed; if some can't be, the dialog asks (with the request) */
  gboolean bind;
  Request *request;
  char *parent_window;
};

static void
grab_data_free (GrabData *data)
{
  if (data->session->pending_bind == data)
    data->session->pending_bind = NULL;

  if (data->request)
    {
      if (data->request->exported)
        request_unexport (data->request);
      g_object_unref (data->request);
    }
  g_free (data->parent_window);
  g_ptr_array_unref (data->shortcuts);
  g_object_unref (data->session);
  g_free (data);
}

/* Answers BindShortcuts with @shortcuts (if there is a call to answer),
 * emits ShortcutsChanged if asked to */
static void
finish_grab_with (GrabData  *data,
                  GPtrArray *shortcuts,
                  gboolean   grabbed)
{
  GlobalShortcutsSession *session = data->session;

  if (data->invocation)
    {
      GVariantBuilder results;

      g_variant_builder_init (&results, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add (&results, "{sv}", "shortcuts",
                             shortcuts_to_variant (shortcuts, grabbed));
      xdp_impl_global_shortcuts_complete_bind_shortcuts (impl,
                                                         data->invocation,
                                                         0,
                                                         g_variant_builder_end (&results));
    }

  if (data->changed && !((Session *) session)->closed)
    xdp_impl_global_shortcuts_emit_shortcuts_changed (impl,
                                                      ((Session *) session)->id,
                                                      shortcuts_to_variant (shortcuts, grabbed));

  grab_data_free (data);
}

static void
finish_grab (GrabData *data)
{
  finish_grab_with (data, data->session->shortcuts, data->session->keys_grabbed);
}

/* Marks the shortcuts in Cinnamon's @failed list (keys in use or not valid)
 * as taken, and the other grabbed ones as not; TRUE if that changed any */
static gboolean
mark_taken (GPtrArray          *shortcuts,
            const char * const *failed,
            gboolean            skip_refused)
{
  gboolean changed = FALSE;

  for (guint i = 0; i < shortcuts->len; i++)
    {
      Shortcut *shortcut = g_ptr_array_index (shortcuts, i);
      gboolean taken;

      /* Left out of the grab: nothing new is known about it */
      if (skip_refused && shortcut->refused_here)
        continue;

      taken = *shortcut->accelerator && failed &&
              g_strv_contains (failed, shortcut->id);
      if (shortcut->taken != taken)
        {
          shortcut->taken = taken;
          changed = TRUE;
        }
    }

  return changed;
}

/* Whether a failed call means Cinnamon (its PortalHandlers) is gone; then
 * the keys are grabbed again once it is back */
static gboolean
is_cinnamon_gone (OrgCinnamonPortalHandlers *proxy,
                  const GError              *error)
{
  g_autofree char *name_owner = NULL;

  if (!portal_handlers || proxy != portal_handlers)
    return TRUE;

  if (g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
      g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER))
    return TRUE;

  /* No reply because it went away while answering */
  name_owner = g_dbus_proxy_get_name_owner (G_DBUS_PROXY (proxy));
  return name_owner == NULL;
}

static void grab_session_keys (GlobalShortcutsSession *session,
                               GDBusMethodInvocation *invocation,
                               gboolean changed);
static void grab_session (GlobalShortcutsSession *session,
                          GDBusMethodInvocation *invocation,
                          gboolean changed);
static void release_held (GlobalShortcutsSession *session,
                          GHashTable             *keep);

static gboolean
on_grab_retry (gpointer user_data)
{
  GlobalShortcutsSession *session = user_data;

  session->grab_retry_id = 0;

  /* The dialog's keys are being tried; they decide */
  if (session->dialog && session->dialog->grab)
    return G_SOURCE_REMOVE;

  if (!((Session *) session)->closed && portal_handlers)
    grab_session_keys (session, NULL, FALSE);

  return G_SOURCE_REMOVE;
}

/* The session's keys are tried again in a moment, a few times at most */
static void
schedule_grab_retry (GlobalShortcutsSession *session)
{
  if (session->grab_retry_id || session->grab_retries >= GRAB_RETRIES ||
      (session->dialog && session->dialog->grab))
    return;

  session->grab_retries++;
  session->grab_retry_id =
    g_timeout_add_seconds_full (G_PRIORITY_DEFAULT, GRAB_RETRY_SECONDS,
                                on_grab_retry, g_object_ref (session),
                                g_object_unref);
}

/* A new grab (not a retry) of the session's keys: earlier retries are
 * dropped and it gets retries of its own */
static void
reset_grab_retries (GlobalShortcutsSession *session)
{
  g_clear_handle_id (&session->grab_retry_id, g_source_remove);
  session->grab_retries = 0;
}

/* BindShortcuts of keys chosen before: Cinnamon answered */
static void
bind_grab_done (GrabData   *data,
                GrabResult  result,
                gboolean    gone,
                gboolean    from_current)
{
  GlobalShortcutsSession *session = data->session;
  gboolean newest = session->pending_bind == data;

  /* Replaced by a newer BindShortcuts, or the session ended: answer with
   * what was asked, the session doesn't change */
  if (!newest || ((Session *) session)->closed)
    {
      finish_grab_with (data, data->shortcuts, result != GRAB_CALL_FAILED);
      return;
    }

  session->pending_bind = NULL;

  /* Some can't be grabbed any more: ask the user again (with those
   * marked); the session keeps its keys until the dialog is accepted */
  if (result == GRAB_KEYS_TAKEN && data->invocation && data->request &&
      data->request->exported && !session->dialog)
    {
      if (portal_handlers)
        grab_session_keys (session, NULL, FALSE);

      g_autoptr(GPtrArray) shortcuts = shortcuts_copy (data->shortcuts);

      /* Just found taken: Allow continues without them, as after the
       * dialog's own grab */
      for (guint i = 0; i < shortcuts->len; i++)
        {
          Shortcut *shortcut = g_ptr_array_index (shortcuts, i);

          shortcut->refused_here = shortcut->taken;
        }

      dialog_open (session, g_steal_pointer (&shortcuts),
                   data->request, data->invocation, data->parent_window);
      data->invocation = NULL;
      /* The dialog has the request now */
      g_clear_object (&data->request);
      grab_data_free (data);
      return;
    }

  g_ptr_array_unref (session->shortcuts);
  session->shortcuts = g_ptr_array_ref (data->shortcuts);
  session->keys_grabbed = result != GRAB_CALL_FAILED;

  /* Answered by a Cinnamon that is gone: grabs of the session meanwhile
   * were left to this bind, so its keys are grabbed now (ShortcutsChanged
   * gives the triggers then) */
  if (!from_current)
    {
      session->keys_grabbed = FALSE;
      if (portal_handlers)
        grab_session (session, NULL, FALSE);
      finish_grab (data);
      return;
    }

  /* Not answered, but Cinnamon is there: try again in a moment; once that
   * works, ShortcutsChanged gives the triggers */
  if (result == GRAB_CALL_FAILED && !gone)
    schedule_grab_retry (session);

  finish_grab (data);
}

static void
on_grab_done (GObject *source,
              GAsyncResult *result,
              gpointer user_data)
{
  GrabData *data = user_data;
  GlobalShortcutsSession *session = data->session;
  g_auto(GStrv) failed = NULL;
  g_autoptr(GError) error = NULL;
  gboolean taken_changed = FALSE;
  gboolean gone = FALSE;
  GrabResult grab_result;

  if (!org_cinnamon_portal_handlers_call_grab_shortcuts_finish (ORG_CINNAMON_PORTAL_HANDLERS (source),
                                                                &failed,
                                                                result,
                                                                &error))
    {
      /* Nothing is known about the keys: they keep what they had */
      g_warning ("Failed to grab global shortcuts: %s", error->message);
      grab_result = GRAB_CALL_FAILED;
      gone = is_cinnamon_gone (ORG_CINNAMON_PORTAL_HANDLERS (source), error);
    }
  else
    {
      for (guint i = 0; failed && failed[i]; i++)
        g_warning ("Global shortcut \"%s\" of %s couldn't be grabbed (the keys are in use or not valid)",
                   failed[i], app_group (session->app_id));
      taken_changed = mark_taken (data->shortcuts,
                                  (const char * const *) failed,
                                  data->skip_refused);
      grab_result = (failed && failed[0]) ? GRAB_KEYS_TAKEN : GRAB_OK;
    }

  /* Keys chosen in the dialog: it stays open unless they were grabbed */
  if (data->dialog)
    {
      GlobalShortcutsDialog *dialog = data->dialog;

      dialog->grab = NULL;
      dialog_grab_done (dialog, grab_result);
      grab_data_free (data);
      return;
    }

  if (data->bind)
    {
      bind_grab_done (data, grab_result, gone,
                      portal_handlers &&
                      ORG_CINNAMON_PORTAL_HANDLERS (source) == portal_handlers);
      return;
    }

  /* The session's own keys (grabbed again, or given back) */
  if (data->shortcuts == session->shortcuts)
    {
      gboolean grabbed = grab_result != GRAB_CALL_FAILED;

      if (grab_result == GRAB_CALL_FAILED)
        {
          /* Not answered, but Cinnamon is there: try again in a moment */
          if (!gone)
            schedule_grab_retry (session);
        }

      /* Keys became taken or free, or grabbed or not: tell the application
       * (an answer to BindShortcuts tells it anyway) */
      if ((taken_changed || grabbed != session->keys_grabbed) && !data->invocation)
        data->changed = TRUE;
      session->keys_grabbed = grabbed;
    }

  finish_grab (data);
}

/* Grabs the data's shortcuts for the session (in place of what it grabbed
 * before) */
static void
grab_shortcuts (GrabData *data)
{
  GlobalShortcutsSession *session = data->session;
  GHashTable *keys = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  GVariantBuilder builder;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(ss)"));
  for (guint i = 0; i < data->shortcuts->len; i++)
    {
      Shortcut *shortcut = g_ptr_array_index (data->shortcuts, i);

      if (!*shortcut->accelerator || (data->skip_refused && shortcut->refused_here))
        continue;
      g_variant_builder_add (&builder, "(ss)", shortcut->id, shortcut->accelerator);
      /* trimmed, as Cinnamon compares them when it keeps a grab */
      g_hash_table_replace (keys, g_strdup (shortcut->id),
                            g_strstrip (g_strdup (shortcut->accelerator)));
    }

  /* A held shortcut whose keys are dropped or changed won't be reported
   * released; one grabbed with the same keys again stays held (Cinnamon
   * keeps that grab, and reports its release) */
  release_held (session, keys);
  g_clear_pointer (&session->grabbed_keys, g_hash_table_unref);
  session->grabbed_keys = keys;

  org_cinnamon_portal_handlers_call_grab_shortcuts (portal_handlers,
                                                    ((Session *) data->session)->id,
                                                    g_variant_builder_end (&builder),
                                                    NULL,
                                                    on_grab_done,
                                                    data);
}

static GrabData *
grab_data_new (GlobalShortcutsSession *session,
               GPtrArray              *shortcuts,
               GDBusMethodInvocation  *invocation,
               gboolean                changed)
{
  GrabData *data = g_new0 (GrabData, 1);

  data->session = g_object_ref (session);
  data->shortcuts = g_ptr_array_ref (shortcuts);
  data->invocation = invocation;
  data->changed = changed;

  return data;
}

/* Grabs the data's keys if Cinnamon is there; finishes at once if not (the
 * keys are grabbed once it is back, and ShortcutsChanged tells then) */
static void
grab_or_finish (GrabData *data)
{
  GlobalShortcutsSession *session = data->session;

  if (!portal_handlers)
    {
      g_warning ("Cinnamon isn't running, global shortcuts are grabbed once it is");

      if (data->bind)
        {
          if (session->pending_bind == data)
            session->pending_bind = NULL;
          g_ptr_array_unref (session->shortcuts);
          session->shortcuts = g_ptr_array_ref (data->shortcuts);
        }
      if (data->shortcuts == session->shortcuts)
        session->keys_grabbed = FALSE;

      finish_grab (data);
      return;
    }

  grab_shortcuts (data);
}

/* Grabs the session's keys (in place of what it grabbed before), then answers
 * the invocation if there is one; for retries */
static void
grab_session_keys (GlobalShortcutsSession *session,
                   GDBusMethodInvocation *invocation,
                   gboolean changed)
{
  g_clear_handle_id (&session->grab_retry_id, g_source_remove);

  /* A BindShortcuts is trying the keys that are about to become the
   * session's; it grabs them (see bind_grab_done()), the older ones
   * aren't grabbed in between */
  if (session->pending_bind && !invocation && !changed)
    return;

  grab_or_finish (grab_data_new (session, session->shortcuts, invocation, changed));
}

/* A new grab of the session's keys */
static void
grab_session (GlobalShortcutsSession *session,
              GDBusMethodInvocation *invocation,
              gboolean changed)
{
  reset_grab_retries (session);
  grab_session_keys (session, invocation, changed);
}

static void
ungrab_session (GlobalShortcutsSession *session)
{
  if (portal_handlers)
    org_cinnamon_portal_handlers_call_ungrab_shortcuts (portal_handlers,
                                                        ((Session *) session)->id,
                                                        NULL, NULL, NULL);
}

static void
emit_deactivated (GlobalShortcutsSession *session,
                  const char             *shortcut_id,
                  guint64                 timestamp)
{
  GVariantBuilder options;

  g_variant_builder_init (&options, G_VARIANT_TYPE_VARDICT);
  xdp_impl_global_shortcuts_emit_deactivated (impl, ((Session *) session)->id,
                                              shortcut_id, timestamp,
                                              g_variant_builder_end (&options));
}

/* Now, on the clock of Cinnamon's timestamps: they are event times in
 * milliseconds (X server time on X11, libinput's on Wayland), both
 * CLOCK_MONOTONIC cut to 32 bits; never before the press */
static guint32
release_time (guint32 pressed)
{
  guint32 now = (guint32) (g_get_monotonic_time () / 1000);

  /* (gint32) of the difference: right across the 32-bit wrap too */
  return (gint32) (now - pressed) >= 0 ? now : pressed;
}

/* Shortcuts still reported pressed whose release won't be reported (their
 * keys are let go or changed, or Cinnamon went away) are reported released
 * now. @keep: the keys grabbed from now on (ID -> accelerator); a held
 * shortcut grabbed with the same keys stays held. NULL releases all. */
static void
release_held (GlobalShortcutsSession *session,
              GHashTable             *keep)
{
  GHashTableIter iter;
  gpointer id, timestamp;

  g_hash_table_iter_init (&iter, session->held);
  while (g_hash_table_iter_next (&iter, &id, &timestamp))
    {
      if (keep && session->grabbed_keys &&
          g_strcmp0 (g_hash_table_lookup (keep, id),
                     g_hash_table_lookup (session->grabbed_keys, id)) == 0 &&
          g_hash_table_contains (keep, id))
        continue;

      if (!((Session *) session)->closed)
        emit_deactivated (session, id,
                          release_time (GPOINTER_TO_UINT (timestamp)));
      g_hash_table_iter_remove (&iter);
    }
}

static void
on_shortcut_activated (OrgCinnamonPortalHandlers *proxy,
                       const char *owner,
                       const char *shortcut_id,
                       guint timestamp,
                       gpointer user_data)
{
  GlobalShortcutsSession *session = g_hash_table_lookup (sessions, owner);
  GVariantBuilder options;

  if (!session)
    return;

  g_variant_builder_init (&options, G_VARIANT_TYPE_VARDICT);
  xdp_impl_global_shortcuts_emit_activated (impl, owner, shortcut_id,
                                            (guint64) timestamp,
                                            g_variant_builder_end (&options));

  /* This Cinnamon reports the release (ShortcutDeactivated); an older one
   * (no ReportsRelease) doesn't, so it is reported right away */
  if (org_cinnamon_portal_handlers_get_reports_release (proxy))
    g_hash_table_insert (session->held, g_strdup (shortcut_id),
                         GUINT_TO_POINTER (timestamp));
  else
    emit_deactivated (session, shortcut_id, timestamp);
}

static void
on_shortcut_deactivated (OrgCinnamonPortalHandlers *proxy,
                         const char *owner,
                         const char *shortcut_id,
                         guint timestamp,
                         gpointer user_data)
{
  GlobalShortcutsSession *session = g_hash_table_lookup (sessions, owner);

  /* Only for a press that was reported (and not released already) */
  if (!session || !g_hash_table_remove (session->held, shortcut_id))
    return;

  emit_deactivated (session, shortcut_id, timestamp);
}

static void
on_portal_handlers_acquired (GObject *source,
                             GAsyncResult *result,
                             gpointer user_data)
{
  g_autoptr(GError) error = NULL;
  OrgCinnamonPortalHandlers *proxy;
  GHashTableIter iter;
  gpointer value;

  proxy = org_cinnamon_portal_handlers_proxy_new_for_bus_finish (result, &error);
  if (!proxy)
    {
      if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning ("Failed to acquire org.cinnamon.PortalHandlers proxy: %s",
                   error->message);
      return;
    }

  portal_handlers = proxy;
  g_signal_connect (portal_handlers, "shortcut-activated",
                    G_CALLBACK (on_shortcut_activated), NULL);
  g_signal_connect (portal_handlers, "shortcut-deactivated",
                    G_CALLBACK (on_shortcut_deactivated), NULL);
  g_debug ("Cinnamon %s shortcut releases",
           org_cinnamon_portal_handlers_get_reports_release (portal_handlers) ?
           "reports" : "doesn't report");

  /* Cinnamon (re)started: grab the keys of the open sessions again */
  g_hash_table_iter_init (&iter, sessions);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    grab_session (value, NULL, FALSE);
}

static void
on_cinnamon_appeared (GDBusConnection *connection,
                      const char *name,
                      const char *name_owner,
                      gpointer user_data)
{
  portal_handlers_cancellable = g_cancellable_new ();
  org_cinnamon_portal_handlers_proxy_new_for_bus (G_BUS_TYPE_SESSION,
                                                  G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                                  "org.Cinnamon",
                                                  "/org/Cinnamon",
                                                  portal_handlers_cancellable,
                                                  on_portal_handlers_acquired,
                                                  NULL);
}

static void
on_cinnamon_vanished (GDBusConnection *connection,
                      const char *name,
                      gpointer user_data)
{
  if (portal_handlers_cancellable)
    {
      g_cancellable_cancel (portal_handlers_cancellable);
      g_clear_object (&portal_handlers_cancellable);
    }
  g_clear_object (&portal_handlers);

  /* Keys held now won't be reported released */
  {
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init (&iter, sessions);
    while (g_hash_table_iter_next (&iter, NULL, &value))
      {
        GlobalShortcutsSession *session = value;

        release_held (session, NULL);
        /* Cinnamon holds none of them any more */
        g_clear_pointer (&session->grabbed_keys, g_hash_table_unref);
      }
  }
}

/* ---- The dialog ---- */

static void dialog_close (GlobalShortcutsDialog *dialog);

static char *
app_display_name (const char *app_id)
{
  g_autofree char *desktop_id = NULL;
  g_autoptr(GDesktopAppInfo) info = NULL;

  if (!app_id || !*app_id)
    return g_strdup (_("An application"));

  desktop_id = g_strconcat (app_id, ".desktop", NULL);
  info = g_desktop_app_info_new (desktop_id);
  if (info)
    return g_strdup (g_app_info_get_display_name (G_APP_INFO (info)));

  return g_strdup (app_id);
}

static void
update_button (GlobalShortcutsDialog *dialog,
               guint index)
{
  Shortcut *shortcut = g_ptr_array_index (dialog->shortcuts, index);
  GtkWidget *button = g_ptr_array_index (dialog->buttons, index);
  g_autofree char *label = NULL;

  if ((int) index == dialog->capturing)
    {
      gtk_button_set_label (GTK_BUTTON (button), _("Press the keys…"));
      return;
    }

  label = accelerator_label (shortcut->accelerator);
  if (shortcut->taken)
    {
      g_autofree char *text = *label ?
                              g_strdup_printf (_("%s (can't be used)"), label) :
                              g_strdup (_("Can't be used"));

      gtk_button_set_label (GTK_BUTTON (button), text);
      gtk_widget_set_tooltip_text (button,
                                   _("These keys can't be used: they are already in use or not valid. "
                                     "Click to choose others."));
      return;
    }

  gtk_button_set_label (GTK_BUTTON (button), *label ? label : _("Disabled"));
  gtk_widget_set_tooltip_text (button, NULL);
}

static void
stop_capturing (GlobalShortcutsDialog *dialog)
{
  int index = dialog->capturing;

  if (index < 0)
    return;

  dialog->capturing = -1;
  gtk_grab_remove (dialog->window);
  update_button (dialog, index);
}

static void
on_shortcut_button_clicked (GtkButton *button,
                            GlobalShortcutsDialog *dialog)
{
  guint index = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (button), "index"));

  stop_capturing (dialog);
  dialog->capturing = index;
  gtk_grab_add (dialog->window);
  update_button (dialog, index);
}

static gboolean
is_function_key (guint keyval)
{
  return keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F35;
}

/* While a shortcut is being changed, the next key combination becomes its
 * keys: Escape cancels, Backspace disables the shortcut. A key alone (other
 * than a function key) isn't taken, since it would stop that key from
 * working anywhere else. */
static gboolean
on_key_press (GtkWidget *widget,
              GdkEventKey *event,
              GlobalShortcutsDialog *dialog)
{
  Shortcut *shortcut;
  GdkModifierType mods;
  guint keyval;

  if (dialog->capturing < 0)
    return GDK_EVENT_PROPAGATE;

  if (event->is_modifier)
    return GDK_EVENT_STOP;

  shortcut = g_ptr_array_index (dialog->shortcuts, dialog->capturing);
  mods = event->state & gtk_accelerator_get_default_mod_mask ();
  keyval = gdk_keyval_to_lower (event->keyval);
  if (keyval == GDK_KEY_ISO_Left_Tab)
    keyval = GDK_KEY_Tab;

  if (mods == 0 && keyval == GDK_KEY_Escape)
    {
      stop_capturing (dialog);
      return GDK_EVENT_STOP;
    }

  if (mods == 0 && keyval == GDK_KEY_BackSpace)
    {
      g_free (shortcut->accelerator);
      shortcut->accelerator = g_strdup ("");
      shortcut->taken = FALSE;
      shortcut->refused_here = FALSE;
      stop_capturing (dialog);
      return GDK_EVENT_STOP;
    }

  if ((mods == 0 && !is_function_key (keyval)) ||
      !gtk_accelerator_valid (keyval, mods))
    {
      gtk_widget_error_bell (widget);
      return GDK_EVENT_STOP;
    }

  g_free (shortcut->accelerator);
  shortcut->accelerator = accelerator_from_key (keyval, mods);
  shortcut->taken = FALSE;
  shortcut->refused_here = FALSE;
  stop_capturing (dialog);

  return GDK_EVENT_STOP;
}

/* The keys of the dialog become the session's; @grabbed says whether
 * Cinnamon already holds them */
static void
dialog_apply (GlobalShortcutsDialog *dialog,
              gboolean               grabbed)
{
  /* dialog_close() drops the dialog's reference */
  GlobalShortcutsSession *session = g_object_ref (dialog->session);
  GDBusMethodInvocation *invocation = dialog->invocation;
  gboolean configure = dialog->request == NULL;

  dialog->invocation = NULL;

  /* Keys that still can't be used were left out on purpose ("continue
   * without them"): they are kept as disabled, so the choice isn't asked
   * again each time the application starts */
  for (guint i = 0; i < dialog->shortcuts->len; i++)
    {
      Shortcut *shortcut = g_ptr_array_index (dialog->shortcuts, i);

      /* Only what this dialog's grab found; older marks were tried again
       * by it (or, without Cinnamon, are kept to be tried later) */
      if (shortcut->refused_here)
        {
          g_free (shortcut->accelerator);
          shortcut->accelerator = g_strdup ("");
          shortcut->taken = FALSE;
          shortcut->refused_here = FALSE;
        }
    }

  g_ptr_array_unref (session->shortcuts);
  session->shortcuts = g_ptr_array_ref (dialog->shortcuts);
  save_shortcuts (session->app_id, session->shortcuts);
  dialog_close (dialog);

  if (grabbed)
    {
      session->keys_grabbed = TRUE;
      finish_grab (grab_data_new (session, session->shortcuts, invocation, configure));
    }
  else
    {
      grab_session (session, invocation, configure);
    }

  g_object_unref (session);
}

/* Whether any of the shortcuts can't be used */
static gboolean
any_taken (GPtrArray *shortcuts)
{
  for (guint i = 0; i < shortcuts->len; i++)
    {
      Shortcut *shortcut = g_ptr_array_index (shortcuts, i);

      if (shortcut->taken && *shortcut->accelerator)
        return TRUE;
    }

  return FALSE;
}

/* While Cinnamon tries the keys, they can't be changed */
static void
dialog_set_waiting (GlobalShortcutsDialog *dialog,
                    gboolean               waiting)
{
  gtk_dialog_set_response_sensitive (GTK_DIALOG (dialog->window),
                                     GTK_RESPONSE_OK, !waiting);
  gtk_widget_set_sensitive (dialog->grid, !waiting);
}

/* Cinnamon answered for the keys of the dialog */
static void
dialog_grab_done (GlobalShortcutsDialog *dialog,
                  GrabResult             result)
{
  GlobalShortcutsSession *session = dialog->session;

  dialog_set_waiting (dialog, FALSE);

  if (result == GRAB_OK)
    {
      dialog_apply (dialog, TRUE);
      return;
    }

  /* Cinnamon may hold some of the dialog's keys now: give it the session's
   * back while the dialog stays open */
  if (portal_handlers)
    grab_session (session, NULL, FALSE);

  if (result == GRAB_CALL_FAILED)
    {
      /* Nothing is known about the keys; Allow tries again */
      gtk_widget_show (dialog->error_label);
    }
  else
    {
      /* The keys that can't be used are marked, and left out when Allow is
       * pressed again, unless the user chooses others for them */
      for (guint i = 0; i < dialog->shortcuts->len; i++)
        {
          Shortcut *shortcut = g_ptr_array_index (dialog->shortcuts, i);

          shortcut->refused_here = shortcut->taken && *shortcut->accelerator;
        }
      gtk_widget_hide (dialog->error_label);
      for (guint i = 0; i < dialog->buttons->len; i++)
        update_button (dialog, i);
      gtk_widget_show (dialog->taken_label);
    }

  gtk_window_present (GTK_WINDOW (dialog->window));
}

static void
dialog_respond (GlobalShortcutsDialog *dialog,
                gboolean allowed)
{
  GDBusMethodInvocation *invocation = dialog->invocation;

  if (allowed)
    {
      /* Still waiting for Cinnamon */
      if (dialog->grab)
        return;

      stop_capturing (dialog);

      /* Without Cinnamon the keys are grabbed once it is back */
      if (!portal_handlers)
        {
          dialog_apply (dialog, FALSE);
          return;
        }

      /* Tried first: keys that are in use (or not valid) can't be grabbed,
       * and the user picks others for them before the dialog closes. Keys
       * already marked so are left out. */
      /* A retry of the session's keys would come after these and undo
       * them */
      reset_grab_retries (dialog->session);
      dialog->grab = grab_data_new (dialog->session, dialog->shortcuts, NULL, FALSE);
      dialog->grab->dialog = dialog;
      dialog->grab->skip_refused = TRUE;
      dialog_set_waiting (dialog, TRUE);
      grab_shortcuts (dialog->grab);
    }
  else
    {
      dialog->invocation = NULL;
      dialog_close (dialog);
      if (invocation)
        {
          GVariantBuilder results;

          g_variant_builder_init (&results, G_VARIANT_TYPE_VARDICT);
          xdp_impl_global_shortcuts_complete_bind_shortcuts (impl, invocation, 1,
                                                             g_variant_builder_end (&results));
        }
    }
}

static void
on_dialog_response (GtkDialog *window,
                    int response_id,
                    GlobalShortcutsDialog *dialog)
{
  dialog_respond (dialog, response_id == GTK_RESPONSE_OK);
}

static gboolean
on_request_close (XdpImplRequest *object,
                  GDBusMethodInvocation *invocation,
                  GlobalShortcutsDialog *dialog)
{
  dialog_respond (dialog, FALSE);
  xdp_impl_request_complete_close (object, invocation);

  return TRUE;
}

static void
dialog_close (GlobalShortcutsDialog *dialog)
{
  GlobalShortcutsSession *session = dialog->session;

  if (session->dialog == dialog)
    session->dialog = NULL;

  /* Keys of the dialog were being tried: give Cinnamon the session's back
   * (asked after that try, so answered after it) */
  if (dialog->grab)
    {
      dialog->grab->dialog = NULL;
      dialog->grab = NULL;
      if (!((Session *) session)->closed)
        grab_session (session, NULL, FALSE);
    }

  if (dialog->request)
    {
      g_signal_handlers_disconnect_by_data (dialog->request, dialog);
      request_unexport (dialog->request);
      g_clear_object (&dialog->request);
    }

  if (dialog->invocation)
    {
      GVariantBuilder results;

      g_variant_builder_init (&results, G_VARIANT_TYPE_VARDICT);
      xdp_impl_global_shortcuts_complete_bind_shortcuts (impl, dialog->invocation, 2,
                                                         g_variant_builder_end (&results));
      dialog->invocation = NULL;
    }

  g_clear_pointer (&dialog->window, gtk_widget_destroy);
  /* Destroying it drops GTK's reference, this one is ours */
  if (dialog->fake_parent)
    {
      gtk_widget_destroy (dialog->fake_parent);
      g_clear_object (&dialog->fake_parent);
    }
  g_clear_object (&dialog->external_parent);
  g_clear_pointer (&dialog->buttons, g_ptr_array_unref);
  g_clear_pointer (&dialog->shortcuts, g_ptr_array_unref);
  g_object_unref (session);
  g_free (dialog);
}

/* Shows the dialog for the session's shortcuts; for BindShortcuts it has the
 * request and the invocation to answer */
static void
dialog_open (GlobalShortcutsSession *session,
             GPtrArray *shortcuts,
             Request *request,
             GDBusMethodInvocation *invocation,
             const char *parent_window)
{
  GlobalShortcutsDialog *dialog = g_new0 (GlobalShortcutsDialog, 1);
  g_autofree char *app_name = app_display_name (session->app_id);
  g_autofree char *heading = NULL;
  GdkDisplay *display;
  GtkWidget *content;
  GtkWidget *box;
  GtkWidget *label;
  GtkWidget *grid;
  gboolean use_header = FALSE;

  dialog->session = g_object_ref (session);
  dialog->shortcuts = shortcuts;
  dialog->request = request ? g_object_ref (request) : NULL;
  dialog->invocation = invocation;
  dialog->buttons = g_ptr_array_new ();
  dialog->capturing = -1;
  session->dialog = dialog;

  if (parent_window && *parent_window)
    {
      dialog->external_parent = create_external_window_from_handle (parent_window);
      if (!dialog->external_parent)
        g_warning ("Failed to associate portal window with parent window %s",
                   parent_window);
    }

  display = dialog->external_parent ?
            external_window_get_display (dialog->external_parent) :
            gdk_display_get_default ();
  dialog->fake_parent = g_object_new (GTK_TYPE_WINDOW,
                                      "type", GTK_WINDOW_TOPLEVEL,
                                      "screen", gdk_display_get_default_screen (display),
                                      NULL);
  g_object_ref_sink (dialog->fake_parent);

  g_object_get (gtk_settings_get_default (), "gtk-dialogs-use-header", &use_header, NULL);
  dialog->window = g_object_new (GTK_TYPE_DIALOG,
                                 "title", _("Keyboard Shortcuts"),
                                 "use-header-bar", use_header,
                                 "transient-for", dialog->fake_parent,
                                 "modal", TRUE,
                                 "resizable", FALSE,
                                 NULL);
  gtk_dialog_add_buttons (GTK_DIALOG (dialog->window),
                          _("_Cancel"), GTK_RESPONSE_CANCEL,
                          request ? _("_Allow") : _("_Save"), GTK_RESPONSE_OK,
                          NULL);
  gtk_dialog_set_default_response (GTK_DIALOG (dialog->window), GTK_RESPONSE_OK);

  content = gtk_dialog_get_content_area (GTK_DIALOG (dialog->window));
  box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_container_set_border_width (GTK_CONTAINER (box), 18);
  gtk_container_add (GTK_CONTAINER (content), box);

  heading = request ?
            g_strdup_printf (_("%s wants to use these keyboard shortcuts"), app_name) :
            g_strdup_printf (_("Keyboard shortcuts of %s"), app_name);
  label = gtk_label_new (heading);
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_line_wrap (GTK_LABEL (label), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (label), 50);
  gtk_style_context_add_class (gtk_widget_get_style_context (label), "title");
  {
    PangoAttrList *attrs = pango_attr_list_new ();
    pango_attr_list_insert (attrs, pango_attr_weight_new (PANGO_WEIGHT_BOLD));
    gtk_label_set_attributes (GTK_LABEL (label), attrs);
    pango_attr_list_unref (attrs);
  }
  gtk_container_add (GTK_CONTAINER (box), label);

  label = gtk_label_new (_("They work in every window, also when the application isn't focused. "
                           "Click a shortcut to change it; Backspace disables it."));
  gtk_label_set_xalign (GTK_LABEL (label), 0);
  gtk_label_set_line_wrap (GTK_LABEL (label), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (label), 50);
  gtk_style_context_add_class (gtk_widget_get_style_context (label), "dim-label");
  gtk_container_add (GTK_CONTAINER (box), label);

  /* Shown when Cinnamon couldn't grab some of the keys */
  dialog->taken_label =
    gtk_label_new (_("Some keys can't be used: they are already in use or not valid. "
                     "Choose other keys for them, or continue without them."));
  gtk_label_set_xalign (GTK_LABEL (dialog->taken_label), 0);
  gtk_label_set_line_wrap (GTK_LABEL (dialog->taken_label), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (dialog->taken_label), 50);
  gtk_style_context_add_class (gtk_widget_get_style_context (dialog->taken_label),
                               "error");
  gtk_container_add (GTK_CONTAINER (box), dialog->taken_label);

  /* Shown when Cinnamon didn't answer */
  dialog->error_label =
    gtk_label_new (_("The keys couldn't be set up. Try again."));
  gtk_label_set_xalign (GTK_LABEL (dialog->error_label), 0);
  gtk_label_set_line_wrap (GTK_LABEL (dialog->error_label), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (dialog->error_label), 50);
  gtk_style_context_add_class (gtk_widget_get_style_context (dialog->error_label),
                               "error");
  gtk_container_add (GTK_CONTAINER (box), dialog->error_label);

  grid = gtk_grid_new ();
  dialog->grid = grid;
  gtk_grid_set_row_spacing (GTK_GRID (grid), 6);
  gtk_grid_set_column_spacing (GTK_GRID (grid), 18);
  gtk_container_add (GTK_CONTAINER (box), grid);

  for (guint i = 0; i < shortcuts->len; i++)
    {
      Shortcut *shortcut = g_ptr_array_index (shortcuts, i);
      GtkWidget *button;

      label = gtk_label_new (*shortcut->description ? shortcut->description : shortcut->id);
      gtk_label_set_xalign (GTK_LABEL (label), 0);
      gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
      gtk_widget_set_hexpand (label, TRUE);
      gtk_grid_attach (GTK_GRID (grid), label, 0, i, 1, 1);

      button = gtk_button_new ();
      gtk_widget_set_size_request (button, 160, -1);
      g_object_set_data (G_OBJECT (button), "index", GUINT_TO_POINTER (i));
      g_signal_connect (button, "clicked",
                        G_CALLBACK (on_shortcut_button_clicked), dialog);
      gtk_grid_attach (GTK_GRID (grid), button, 1, i, 1, 1);
      g_ptr_array_add (dialog->buttons, button);
      update_button (dialog, i);
    }

  g_signal_connect (dialog->window, "key-press-event",
                    G_CALLBACK (on_key_press), dialog);
  g_signal_connect (dialog->window, "response",
                    G_CALLBACK (on_dialog_response), dialog);
  if (request)
    g_signal_connect (request, "handle-close",
                      G_CALLBACK (on_request_close), dialog);

  gtk_widget_show_all (content);
  gtk_widget_set_visible (dialog->taken_label, any_taken (shortcuts));
  gtk_widget_hide (dialog->error_label);
  gtk_widget_realize (dialog->window);
  if (dialog->external_parent)
    external_window_set_parent_of (dialog->external_parent,
                                   gtk_widget_get_window (dialog->window));
  gtk_window_present (GTK_WINDOW (dialog->window));
}

/* ---- The portal ---- */

static GlobalShortcutsSession *
lookup_global_shortcuts_session (const char *session_handle)
{
  Session *session = lookup_session (session_handle);

  if (!session ||
      !G_TYPE_CHECK_INSTANCE_TYPE (session, global_shortcuts_session_get_type ()))
    return NULL;

  return (GlobalShortcutsSession *) session;
}

static gboolean
handle_create_session (XdpImplGlobalShortcuts *object,
                       GDBusMethodInvocation *invocation,
                       const char *arg_handle,
                       const char *arg_session_handle,
                       const char *arg_app_id,
                       GVariant *arg_options)
{
  g_autoptr(GError) error = NULL;
  GlobalShortcutsSession *session;
  GVariantBuilder results;
  int response = 0;

  session = g_object_new (global_shortcuts_session_get_type (),
                          "id", arg_session_handle,
                          NULL);
  session->app_id = g_strdup (arg_app_id);

  if (!session_export ((Session *) session,
                       g_dbus_method_invocation_get_connection (invocation),
                       &error))
    {
      g_warning ("Failed to create global shortcuts session: %s", error->message);
      g_object_unref (session);
      response = 2;
    }
  else
    {
      g_hash_table_insert (sessions, g_strdup (arg_session_handle), session);
    }

  g_variant_builder_init (&results, G_VARIANT_TYPE_VARDICT);
  xdp_impl_global_shortcuts_complete_create_session (object, invocation, response,
                                                     g_variant_builder_end (&results));

  return TRUE;
}

static gboolean
handle_bind_shortcuts (XdpImplGlobalShortcuts *object,
                       GDBusMethodInvocation *invocation,
                       const char *arg_handle,
                       const char *arg_session_handle,
                       GVariant *arg_shortcuts,
                       const char *arg_parent_window,
                       GVariant *arg_options)
{
  GlobalShortcutsSession *session;
  g_autoptr(GKeyFile) key_file = NULL;
  g_autoptr(GPtrArray) shortcuts = NULL;
  g_autoptr(Request) request = NULL;
  g_autofree char *preferred_group = NULL;
  gboolean all_remembered = TRUE;
  GVariantIter iter;
  const char *id;
  GVariant *props;

  session = lookup_global_shortcuts_session (arg_session_handle);
  if (!session || session->dialog)
    {
      GVariantBuilder results;

      g_warning ("BindShortcuts on a missing session or while its dialog is open");
      g_variant_builder_init (&results, G_VARIANT_TYPE_VARDICT);
      xdp_impl_global_shortcuts_complete_bind_shortcuts (object, invocation, 2,
                                                         g_variant_builder_end (&results));
      return TRUE;
    }

  key_file = load_shortcuts_file (NULL);
  preferred_group = app_preferred_group (session->app_id);
  shortcuts = g_ptr_array_new_with_free_func ((GDestroyNotify) shortcut_free);

  g_variant_iter_init (&iter, arg_shortcuts);
  while (g_variant_iter_next (&iter, "(&s@a{sv})", &id, &props))
    {
      const char *description = NULL;
      const char *trigger = NULL;
      g_autofree char *accelerator = NULL;
      g_autofree char *preferred = NULL;
      g_autofree char *asked_before = NULL;
      g_autofree char *key = shortcut_file_key (id);
      Shortcut *shortcut;

      /* Rows written before IDs were escaped have the ID as it is */
      if (legacy_file_key (id, key) &&
          !g_key_file_has_key (key_file, app_group (session->app_id), key, NULL) &&
          g_key_file_has_key (key_file, app_group (session->app_id), id, NULL))
        {
          g_free (key);
          key = g_strdup (id);
        }

      g_variant_lookup (props, "description", "&s", &description);
      g_variant_lookup (props, "preferred_trigger", "&s", &trigger);
      preferred = accelerator_from_trigger (trigger);

      if (g_key_file_has_key (key_file, app_group (session->app_id), key, NULL))
        accelerator = g_key_file_get_string (key_file, app_group (session->app_id), key, NULL);

      /* What the application asked for when the user chose the keys; for
       * keys chosen before that was kept, the keys themselves */
      asked_before = g_key_file_get_string (key_file, preferred_group, key, NULL);
      if (!asked_before && accelerator)
        asked_before = g_strdup (accelerator);

      /* Keys not chosen yet, or the application now asks for others (its
       * user changed them in its own settings): ask, offering those */
      if (!accelerator ||
          (preferred && *preferred && g_strcmp0 (preferred, asked_before) != 0))
        {
          all_remembered = FALSE;
          g_free (accelerator);
          accelerator = g_strdup (preferred);
        }

      shortcut = shortcut_new (id, description, accelerator);
      shortcut->preferred = g_strdup (preferred ? preferred : "");
      g_ptr_array_add (shortcuts, shortcut);
      g_variant_unref (props);
    }

  request = request_new (g_dbus_method_invocation_get_sender (invocation),
                         session->app_id, arg_handle);
  request_export (request, g_dbus_method_invocation_get_connection (invocation));

  /* Keys the user already chose for this application are used as they are;
   * if some can't be grabbed any more, the dialog asks (see on_grab_done) */
  if (all_remembered)
    {
      GrabData *data;

      /* They become the session's once grabbed (see bind_grab_done()) */
      reset_grab_retries (session);
      data = grab_data_new (session, shortcuts, invocation, FALSE);
      data->bind = TRUE;
      session->pending_bind = data;
      data->request = g_object_ref (request);
      data->parent_window = g_strdup (arg_parent_window);
      grab_or_finish (data);
      return TRUE;
    }

  dialog_open (session, g_steal_pointer (&shortcuts), request, invocation,
               arg_parent_window);

  return TRUE;
}

static gboolean
handle_list_shortcuts (XdpImplGlobalShortcuts *object,
                       GDBusMethodInvocation *invocation,
                       const char *arg_handle,
                       const char *arg_session_handle)
{
  GlobalShortcutsSession *session = lookup_global_shortcuts_session (arg_session_handle);
  GVariantBuilder results;

  g_variant_builder_init (&results, G_VARIANT_TYPE_VARDICT);
  if (!session)
    {
      xdp_impl_global_shortcuts_complete_list_shortcuts (object, invocation, 2,
                                                         g_variant_builder_end (&results));
      return TRUE;
    }

  /* While a BindShortcuts is being grabbed, its keys are the ones that
   * count; they don't trigger anything yet */
  if (session->pending_bind)
    g_variant_builder_add (&results, "{sv}", "shortcuts",
                           shortcuts_to_variant (session->pending_bind->shortcuts,
                                                 FALSE));
  else
    g_variant_builder_add (&results, "{sv}", "shortcuts",
                           shortcuts_to_variant (session->shortcuts,
                                                 session->keys_grabbed));
  xdp_impl_global_shortcuts_complete_list_shortcuts (object, invocation, 0,
                                                     g_variant_builder_end (&results));

  return TRUE;
}

static gboolean
handle_configure_shortcuts (XdpImplGlobalShortcuts *object,
                            GDBusMethodInvocation *invocation,
                            const char *arg_session_handle,
                            const char *arg_parent_window,
                            GVariant *arg_options)
{
  GlobalShortcutsSession *session = lookup_global_shortcuts_session (arg_session_handle);

  /* Not while a BindShortcuts is being grabbed: the dialog would show (and
   * could save) the keys it replaces */
  if (session && session->pending_bind)
    g_warning ("ConfigureShortcuts while the shortcuts are being bound; ignored");
  else if (session && !session->dialog && session->shortcuts->len > 0)
    dialog_open (session, shortcuts_copy (session->shortcuts), NULL, NULL,
                 arg_parent_window);

  xdp_impl_global_shortcuts_complete_configure_shortcuts (object, invocation);

  return TRUE;
}

gboolean
global_shortcuts_init (GDBusConnection *connection,
                       GError **error)
{
  impl_connection = connection;
  sessions = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  impl = xdp_impl_global_shortcuts_skeleton_new ();
  g_object_set (impl, "version", 2, NULL);

  g_signal_connect (impl, "handle-create-session",
                    G_CALLBACK (handle_create_session), NULL);
  g_signal_connect (impl, "handle-bind-shortcuts",
                    G_CALLBACK (handle_bind_shortcuts), NULL);
  g_signal_connect (impl, "handle-list-shortcuts",
                    G_CALLBACK (handle_list_shortcuts), NULL);
  g_signal_connect (impl, "handle-configure-shortcuts",
                    G_CALLBACK (handle_configure_shortcuts), NULL);

  if (!g_dbus_interface_skeleton_export (G_DBUS_INTERFACE_SKELETON (impl),
                                         connection,
                                         DESKTOP_PORTAL_OBJECT_PATH,
                                         error))
    return FALSE;

  g_bus_watch_name_on_connection (connection,
                                  "org.Cinnamon",
                                  G_BUS_NAME_WATCHER_FLAGS_NONE,
                                  on_cinnamon_appeared,
                                  on_cinnamon_vanished,
                                  NULL, NULL);

  g_debug ("providing %s",
           g_dbus_interface_skeleton_get_info (G_DBUS_INTERFACE_SKELETON (impl))->name);

  return TRUE;
}

/* ---- Session ---- */

static void
global_shortcuts_session_close (Session *session)
{
  GlobalShortcutsSession *shortcuts_session = (GlobalShortcutsSession *) session;

  if (shortcuts_session->dialog)
    dialog_respond (shortcuts_session->dialog, FALSE);

  g_clear_handle_id (&shortcuts_session->grab_retry_id, g_source_remove);
  /* Closed: nobody to tell about keys still held */
  release_held (shortcuts_session, NULL);
  ungrab_session (shortcuts_session);
  g_hash_table_remove (sessions, session->id);
}

static void
global_shortcuts_session_finalize (GObject *object)
{
  GlobalShortcutsSession *session = (GlobalShortcutsSession *) object;

  g_free (session->app_id);
  g_clear_pointer (&session->shortcuts, g_ptr_array_unref);
  g_clear_pointer (&session->held, g_hash_table_unref);
  g_clear_pointer (&session->grabbed_keys, g_hash_table_unref);

  G_OBJECT_CLASS (global_shortcuts_session_parent_class)->finalize (object);
}

static void
global_shortcuts_session_init (GlobalShortcutsSession *session)
{
  session->shortcuts = g_ptr_array_new_with_free_func ((GDestroyNotify) shortcut_free);
  session->held = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
}

static void
global_shortcuts_session_class_init (GlobalShortcutsSessionClass *klass)
{
  GObjectClass *gobject_class = (GObjectClass *) klass;
  SessionClass *session_class = (SessionClass *) klass;

  gobject_class->finalize = global_shortcuts_session_finalize;
  session_class->close = global_shortcuts_session_close;
}
