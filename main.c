/*
 * velloreg - pinned clipboard registers for KDE Plasma.
 *
 * A tiny companion to Klipper: the things you always need at hand (emails,
 * commands, addresses, passwords) live in "registers" r0, r1, r2... one click
 * away from the system tray.
 *
 * Single file. Tray icon via StatusNotifierItem (D-Bus), a popup anchored to
 * the panel through layer-shell with KWin blur (org_kde_kwin_blur), copying via
 * wlr data-control (the protocol Klipper itself uses), and one JSON file for
 * storage: ~/.velloreg (mode 0600).
 *
 * Build:   make            (see Makefile; plain command below)
 *   clang -std=c17 -O2 -Wall -Wextra -Wpedantic -o velloreg main.c -lm \
 *     $(pkg-config --cflags --libs gtk+-3.0 gtk-layer-shell-0 \
 *       json-glib-1.0 wayland-client)
 *
 * Usage:
 *   velloreg              start in the tray (if already running: toggle popup)
 *   velloreg --toggle     toggle the popup
 *   velloreg --list       list registers (never prints secret contents)
 *   velloreg --quit       quit the running instance
 *   velloreg --version    print the version
 *
 * ~/.velloreg format:
 *   [ { "label": "Name", "text": "content", "secret": false }, ... ]
 * Secret registers show as dots, are copied with
 * x-kde-passwordManagerHint=secret (Klipper keeps them out of its history)
 * and are cleared from the clipboard after 30 seconds.
 *
 * The file is never overwritten when it cannot be read or parsed, and changes
 * made outside the app are reloaded before the app writes anything.
 *
 * SPDX-License-Identifier: MIT (see LICENSE)
 */
#define _DEFAULT_SOURCE /* explicit_bzero, st_mtim */
#include <gdk/gdkwayland.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-prototypes" /* library header */
#include <gtk-layer-shell.h>
#pragma GCC diagnostic pop
#include <errno.h>
#include <gtk/gtk.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>

#define APP_ID "com.velloware.velloreg"
#define APP_NAME "velloreg"
#define APP_VERSION "1.0.0"
#define STORE_NAME ".velloreg"
#define TRAY_ICON "velloreg-tray"
#define WIN_W 400
#define WIN_H 460
#define RADIUS 12
#define SECRET_SECS 30
#define RELOAD_DEBOUNCE_MS 300
#define FLASH_SECS 4

/* ---- KWin blur protocol ---- */
/* Hand-written from plasma-wayland-protocols/blur.xml (v1). */
extern const struct wl_interface wl_surface_interface;
extern const struct wl_interface wl_region_interface;
static const struct wl_interface org_kde_kwin_blur_interface;
static const struct wl_interface *blur_types[] = {
    &org_kde_kwin_blur_interface, &wl_surface_interface, /* create */
    &wl_surface_interface,                               /* unset */
    &wl_region_interface,                                /* set_region */
};
static const struct wl_message blur_manager_requests[] = {
    {"create", "no", blur_types + 0},
    {"unset", "o", blur_types + 2},
};
static const struct wl_message blur_requests[] = {
    {"commit", "", blur_types},
    {"set_region", "?o", blur_types + 3},
    {"release", "", blur_types},
};
static const struct wl_interface org_kde_kwin_blur_interface = {
    "org_kde_kwin_blur", 1, 3, blur_requests, 0, NULL,
};
static const struct wl_interface org_kde_kwin_blur_manager_interface = {
    "org_kde_kwin_blur_manager", 1, 2, blur_manager_requests, 0, NULL,
};

/* ---- wlr data-control protocol (the one Klipper itself uses) ---- */
/* Hand-written from wlr-protocols wlr-data-control-unstable-v1.xml (v2).
 * Unlike wl_data_device it needs no input serial or keyboard focus, so a copy
 * works right after a click and the selection can be cleared from a timer. */
extern const struct wl_interface wl_seat_interface;
static const struct wl_interface zwlr_data_control_source_v1_interface;
static const struct wl_interface zwlr_data_control_device_v1_interface;
static const struct wl_interface zwlr_data_control_offer_v1_interface;
static const struct wl_interface *dc_types[] = {
    NULL,
    NULL,
    &zwlr_data_control_source_v1_interface, /* create_data_source, set_* */
    &zwlr_data_control_device_v1_interface, /* get_data_device */
    &wl_seat_interface,
    &zwlr_data_control_offer_v1_interface, /* data_offer, selection */
};
static const struct wl_message dc_manager_requests[] = {
    {"create_data_source", "n", dc_types + 2},
    {"get_data_device", "no", dc_types + 3},
    {"destroy", "", dc_types},
};
static const struct wl_message dc_device_requests[] = {
    {"set_selection", "?o", dc_types + 2},
    {"destroy", "", dc_types},
    {"set_primary_selection", "2?o", dc_types + 2},
};
static const struct wl_message dc_device_events[] = {
    {"data_offer", "n", dc_types + 5},
    {"selection", "?o", dc_types + 5},
    {"finished", "", dc_types},
    {"primary_selection", "2?o", dc_types + 5},
};
static const struct wl_message dc_source_requests[] = {
    {"offer", "s", dc_types},
    {"destroy", "", dc_types},
};
static const struct wl_message dc_source_events[] = {
    {"send", "sh", dc_types},
    {"cancelled", "", dc_types},
};
static const struct wl_message dc_offer_requests[] = {
    {"receive", "sh", dc_types},
    {"destroy", "", dc_types},
};
static const struct wl_message dc_offer_events[] = {
    {"offer", "s", dc_types},
};
static const struct wl_interface zwlr_data_control_manager_v1_interface = {
    "zwlr_data_control_manager_v1", 2, 3, dc_manager_requests, 0, NULL,
};
static const struct wl_interface zwlr_data_control_device_v1_interface = {
    "zwlr_data_control_device_v1",
    2,
    3,
    dc_device_requests,
    4,
    dc_device_events,
};
static const struct wl_interface zwlr_data_control_source_v1_interface = {
    "zwlr_data_control_source_v1",
    1,
    2,
    dc_source_requests,
    2,
    dc_source_events,
};
static const struct wl_interface zwlr_data_control_offer_v1_interface = {
    "zwlr_data_control_offer_v1", 1, 2, dc_offer_requests, 1, dc_offer_events,
};

static struct wl_compositor *wl_comp;
static struct wl_proxy *blur_mgr;
static struct wl_proxy *blur_obj;
static struct wl_surface *blur_surface; /* surface blur_obj belongs to */
static struct wl_region *blur_region;
static struct wl_proxy *dc_mgr;
static struct wl_proxy *dc_device;
static struct wl_proxy *dc_source; /* our live selection, if any */

static void reg_global(void *d, struct wl_registry *r, uint32_t name,
                       const char *iface, uint32_t ver) {
  (void)d;
  /* Bind each global once; a later re-announcement is ignored. */
  if (!wl_comp && strcmp(iface, "wl_compositor") == 0)
    wl_comp = wl_registry_bind(r, name, &wl_compositor_interface, 1);
  else if (!blur_mgr && strcmp(iface, "org_kde_kwin_blur_manager") == 0)
    blur_mgr =
        wl_registry_bind(r, name, &org_kde_kwin_blur_manager_interface, 1);
  else if (!dc_mgr && strcmp(iface, "zwlr_data_control_manager_v1") == 0)
    dc_mgr = wl_registry_bind(r, name, &zwlr_data_control_manager_v1_interface,
                              ver < 2 ? ver : 2);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) {
  (void)d;
  (void)r;
  (void)n;
}
static const struct wl_registry_listener reg_listener = {reg_global,
                                                         reg_remove};

/* ---- Data model ---- */
typedef struct {
  char *label;
  char *text;
  gboolean secret;
} Item;

typedef enum { READ_OK, READ_MISSING, READ_EMPTY, READ_BAD } ReadResult;

static GPtrArray *items;      /* Item* */
static char *store_path;      /* ~/.velloreg */
static gboolean store_broken; /* unreadable/invalid: never overwrite */
static char *store_error;     /* why it is broken, for the UI */

/* What the file looked like the last time we read or wrote it. */
static struct {
  gboolean valid;
  dev_t dev;
  ino_t ino;
  long long mtime_ns;
  off_t size;
} disk_stamp;

static void wipe_free(char *s) {
  if (!s)
    return;
  explicit_bzero(s, strlen(s));
  g_free(s);
}

static void item_free(gpointer p) {
  Item *it = p;
  g_free(it->label);
  wipe_free(it->text);
  g_free(it);
}

static GPtrArray *new_items(void) {
  return g_ptr_array_new_with_free_func(item_free);
}

static gboolean stat_store(struct stat *sb) {
  return lstat(store_path, sb) == 0;
}

static void remember_disk_state(void) {
  struct stat sb;
  disk_stamp.valid = stat_store(&sb);
  if (!disk_stamp.valid)
    return;
  disk_stamp.dev = sb.st_dev;
  disk_stamp.ino = sb.st_ino;
  disk_stamp.mtime_ns =
      (long long)sb.st_mtim.tv_sec * 1000000000LL + sb.st_mtim.tv_nsec;
  disk_stamp.size = sb.st_size;
}

/* TRUE when the file on disk differs from what we last read or wrote. A
 * missing file is not a change: editors briefly remove it while saving. */
static gboolean disk_changed(void) {
  struct stat sb;
  if (!stat_store(&sb))
    return FALSE;
  if (!disk_stamp.valid)
    return TRUE;
  long long mt =
      (long long)sb.st_mtim.tv_sec * 1000000000LL + sb.st_mtim.tv_nsec;
  return sb.st_dev != disk_stamp.dev || sb.st_ino != disk_stamp.ino ||
         mt != disk_stamp.mtime_ns || sb.st_size != disk_stamp.size;
}

/* Tighten permissions of a regular file only (never follow a symlink). */
static void fix_permissions(void) {
  struct stat sb;
  if (stat_store(&sb) && S_ISREG(sb.st_mode) && (sb.st_mode & 077))
    g_chmod(store_path, 0600);
}

static void set_broken(char *why) {
  store_broken = TRUE;
  g_free(store_error);
  store_error = why;
  g_warning("velloreg: %s: %s; not overwriting it", store_path, why);
}

static void clear_broken(void) {
  store_broken = FALSE;
  g_clear_pointer(&store_error, g_free);
}

static const char *member_string(JsonObject *o, const char *name,
                                 gboolean *bad) {
  JsonNode *n = json_object_get_member(o, name);
  if (!n || JSON_NODE_HOLDS_NULL(n))
    return "";
  if (!JSON_NODE_HOLDS_VALUE(n) ||
      json_node_get_value_type(n) != G_TYPE_STRING) {
    *bad = TRUE;
    return "";
  }
  const char *s = json_node_get_string(n);
  return s ? s : "";
}

/* Anything but a real JSON boolean fails closed: treated as secret. */
static gboolean member_secret(JsonObject *o, gboolean *bad) {
  JsonNode *n = json_object_get_member(o, "secret");
  if (!n || JSON_NODE_HOLDS_NULL(n))
    return FALSE;
  if (!JSON_NODE_HOLDS_VALUE(n) ||
      json_node_get_value_type(n) != G_TYPE_BOOLEAN) {
    *bad = TRUE;
    return TRUE;
  }
  return json_node_get_boolean(n);
}

static ReadResult parse_store(const char *data, gsize len, GPtrArray *out,
                              char **why) {
  gsize i = 0;
  while (i < len && g_ascii_isspace(data[i]))
    i++;
  if (i == len)
    return READ_EMPTY;
  /* An embedded NUL would silently truncate a value on the next save. */
  if (memchr(data, '\0', len) || g_strstr_len(data, (gssize)len, "\\u0000")) {
    *why = g_strdup("contains a null character (\\u0000)");
    return READ_BAD;
  }

  ReadResult r = READ_OK;
  JsonParser *p = json_parser_new();
  GError *err = NULL;
  if (!json_parser_load_from_data(p, data, (gssize)len, &err)) {
    *why = g_strdup("is not valid JSON");
    g_error_free(err);
    r = READ_BAD;
  } else {
    JsonNode *root = json_parser_get_root(p);
    if (!root || !JSON_NODE_HOLDS_ARRAY(root)) {
      *why = g_strdup("must be a JSON array: [ ... ]");
      r = READ_BAD;
    } else {
      JsonArray *a = json_node_get_array(root);
      for (guint k = 0; k < json_array_get_length(a) && r == READ_OK; k++) {
        JsonNode *n = json_array_get_element(a, k);
        if (!JSON_NODE_HOLDS_OBJECT(n)) {
          *why = g_strdup_printf("item %u is not an object { }", k);
          r = READ_BAD;
          break;
        }
        JsonObject *o = json_node_get_object(n);
        gboolean bad = FALSE;
        Item *it = g_new0(Item, 1);
        it->label = g_strdup(member_string(o, "label", &bad));
        it->text = g_strdup(member_string(o, "text", &bad));
        it->secret = member_secret(o, &bad);
        g_ptr_array_add(out, it);
        if (bad) {
          *why = g_strdup_printf("item %u has a field of the wrong type "
                                 "(label and text are strings, secret is "
                                 "true/false)",
                                 k);
          r = READ_BAD;
        }
      }
    }
  }
  g_object_unref(p);
  return r;
}

static ReadResult store_read(GPtrArray *out, char **why) {
  gchar *data = NULL;
  gsize len = 0;
  GError *err = NULL;
  if (!g_file_get_contents(store_path, &data, &len, &err)) {
    ReadResult r = g_error_matches(err, G_FILE_ERROR, G_FILE_ERROR_NOENT)
                       ? READ_MISSING
                       : READ_BAD;
    if (r == READ_BAD)
      *why = g_strdup_printf("could not read the file (%s)", err->message);
    g_error_free(err);
    return r;
  }
  ReadResult r = parse_store(data, len, out, why);
  explicit_bzero(data, len);
  g_free(data);
  return r;
}

static void replace_items(GPtrArray *fresh) {
  g_ptr_array_unref(items);
  items = fresh;
}

static gboolean store_save(void) {
  if (store_broken)
    return FALSE;
  JsonBuilder *b = json_builder_new();
  json_builder_begin_array(b);
  for (guint i = 0; i < items->len; i++) {
    Item *it = items->pdata[i];
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "label");
    json_builder_add_string_value(b, it->label);
    json_builder_set_member_name(b, "text");
    json_builder_add_string_value(b, it->text);
    json_builder_set_member_name(b, "secret");
    json_builder_add_boolean_value(b, it->secret);
    json_builder_end_object(b);
  }
  json_builder_end_array(b);

  JsonGenerator *g = json_generator_new();
  JsonNode *root = json_builder_get_root(b);
  json_generator_set_root(g, root);
  json_generator_set_pretty(g, TRUE);
  gsize len = 0;
  gchar *data = json_generator_to_data(g, &len);

  /* Atomic: temp file (O_EXCL, mode 0600) + fsync + rename. */
  GError *err = NULL;
  gboolean ok =
      g_file_set_contents_full(store_path, data, (gssize)len,
                               G_FILE_SET_CONTENTS_CONSISTENT, 0600, &err);
  if (!ok) {
    g_warning("velloreg: could not save %s: %s", store_path, err->message);
    g_error_free(err);
  }
  remember_disk_state();
  wipe_free(data);
  json_node_unref(root);
  g_object_unref(g);
  g_object_unref(b);
  return ok;
}

/* Startup only: the one place that may create the file. */
static void store_init(void) {
  GPtrArray *fresh = new_items();
  char *why = NULL;
  switch (store_read(fresh, &why)) {
  case READ_OK:
  case READ_EMPTY:
    replace_items(fresh);
    break;
  case READ_MISSING:
    replace_items(fresh);
    store_save(); /* create "[]" with mode 0600 */
    break;
  case READ_BAD:
    set_broken(why);
    g_ptr_array_unref(fresh);
    break;
  }
  fix_permissions();
  remember_disk_state();
}

/* ---- UI state ---- */
static GtkApplication *app;
static GtkWidget *win, *stack, *search, *listbox, *placeholder, *status_lbl;
static GtkWidget *ed_title, *ed_name, *ed_text, *ed_pass, *ed_secret,
    *ed_content, *ed_error;
static int editing = -1; /* -1 = new register */
static char *edit_orig_label;
static gboolean edit_orig_secret;
static gint64 last_hide;
static int last_x = -1, last_y = -1;
static int popup_gap = 4; /* distance from the panel */
static gboolean reload_pending;
static guint reload_timer, flash_timer, blur_retry, armed_timer;
static int armed_delete = -1;

static void rebuild_list(void);
static void hide_popup(void);

static gboolean editor_open(void) {
  return g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(stack)),
                   "edit") == 0;
}

/* ---- Footer status ---- */
static guint visible_rows(void) {
  guint n = 0;
  for (int i = 0;; i++) {
    GtkListBoxRow *r = gtk_list_box_get_row_at_index(GTK_LIST_BOX(listbox), i);
    if (!r)
      break;
    if (gtk_widget_get_child_visible(GTK_WIDGET(r)))
      n++;
  }
  return n;
}

static void update_status(void) {
  if (flash_timer)
    return;
  GtkStyleContext *sc = gtk_widget_get_style_context(status_lbl);
  gtk_style_context_remove_class(sc, "warn");
  char *s;
  if (store_broken)
    s = g_strdup("file has a problem");
  else if (gtk_entry_get_text(GTK_ENTRY(search))[0])
    s = g_strdup_printf("%u/%u reg", visible_rows(), items->len);
  else
    s = g_strdup_printf("%u reg", items->len);
  gtk_label_set_text(GTK_LABEL(status_lbl), s);
  g_free(s);
}

static gboolean flash_end(gpointer d) {
  (void)d;
  flash_timer = 0;
  update_status();
  return G_SOURCE_REMOVE;
}

static void flash(const char *msg) {
  if (flash_timer)
    g_source_remove(flash_timer);
  gtk_label_set_text(GTK_LABEL(status_lbl), msg);
  gtk_style_context_add_class(gtk_widget_get_style_context(status_lbl), "warn");
  flash_timer = g_timeout_add_seconds(FLASH_SECS, flash_end, NULL);
}

/* ---- Reloading changes made outside the app ---- */
static void store_reload(void) {
  GPtrArray *fresh = new_items();
  char *why = NULL;
  ReadResult r = store_read(fresh, &why);
  if (r == READ_OK) {
    clear_broken();
    replace_items(fresh);
  } else if (r == READ_BAD) {
    set_broken(why);
    g_ptr_array_unref(fresh);
  } else {
    /* Missing or empty: most likely an editor halfway through a save.
     * Keep what we have and write nothing; the next event brings the rest. */
    g_ptr_array_unref(fresh);
  }
  remember_disk_state();
  fix_permissions();
  reload_pending = FALSE;
  rebuild_list();
}

static gboolean reload_due(gpointer d) {
  (void)d;
  reload_timer = 0;
  if (!disk_changed())
    return G_SOURCE_REMOVE; /* our own save, or nothing new */
  if (editor_open())
    reload_pending = TRUE; /* applied when the editor closes */
  else
    store_reload();
  return G_SOURCE_REMOVE;
}

static void on_store_changed(GFileMonitor *m, GFile *f, GFile *o,
                             GFileMonitorEvent ev, gpointer d) {
  (void)m;
  (void)f;
  (void)o;
  (void)ev;
  (void)d;
  if (reload_timer)
    g_source_remove(reload_timer);
  reload_timer = g_timeout_add(RELOAD_DEBOUNCE_MS, reload_due, NULL);
}

/* Call before any change: never write over edits made outside the app. */
static gboolean store_ready_for_change(void) {
  if (store_broken) {
    flash("~/.velloreg has a problem: nothing saved");
    return FALSE;
  }
  if (reload_pending || disk_changed()) {
    store_reload();
    if (!store_broken)
      flash("file changed on disk: reloaded, try again");
    return FALSE;
  }
  return TRUE;
}

/* ---- Clipboard ---- */
static char *clip_text;
static gboolean clip_secret;
static guint clip_timer;

static void clip_get(GtkClipboard *cb, GtkSelectionData *sd, guint info,
                     gpointer d) {
  (void)cb;
  (void)d;
  if (!clip_text)
    return;
  if (info == 1)
    gtk_selection_data_set(sd, gtk_selection_data_get_target(sd), 8,
                           (const guchar *)"secret", 6);
  else
    gtk_selection_data_set_text(sd, clip_text, -1);
}

static void clip_clear(GtkClipboard *cb, gpointer d) {
  (void)cb;
  (void)d;
  wipe_free(clip_text);
  clip_text = NULL;
  clip_secret = FALSE;
}

/* data-control listeners: we never read other clients' offers, just free
 * them. */
typedef struct {
  void (*offer)(void *, struct wl_proxy *, const char *);
} DcOfferListener;
typedef struct {
  void (*data_offer)(void *, struct wl_proxy *, struct wl_proxy *);
  void (*selection)(void *, struct wl_proxy *, struct wl_proxy *);
  void (*finished)(void *, struct wl_proxy *);
  void (*primary_selection)(void *, struct wl_proxy *, struct wl_proxy *);
} DcDeviceListener;
typedef struct {
  void (*send)(void *, struct wl_proxy *, const char *, int32_t);
  void (*cancelled)(void *, struct wl_proxy *);
} DcSourceListener;

static void dc_offer_mime(void *d, struct wl_proxy *offer, const char *mime) {
  (void)d;
  (void)offer;
  (void)mime;
}
static const DcOfferListener dc_offer_listener = {dc_offer_mime};

static void dc_data_offer(void *d, struct wl_proxy *dev, struct wl_proxy *o) {
  (void)d;
  (void)dev;
  wl_proxy_add_listener(o, (void (**)(void))&dc_offer_listener, NULL);
}
static void dc_drop_offer(void *d, struct wl_proxy *dev, struct wl_proxy *o) {
  (void)d;
  (void)dev;
  if (o)
    wl_proxy_marshal_flags(o, 1, NULL, wl_proxy_get_version(o),
                           WL_MARSHAL_FLAG_DESTROY);
}
static void dc_finished(void *d, struct wl_proxy *dev) {
  (void)d;
  wl_proxy_marshal_flags(dev, 1, NULL, wl_proxy_get_version(dev),
                         WL_MARSHAL_FLAG_DESTROY);
  dc_device = NULL;
}
static const DcDeviceListener dc_device_listener = {
    dc_data_offer, dc_drop_offer, dc_finished, dc_drop_offer};

/* A paste in progress: written without blocking the UI. */
typedef struct {
  int fd;
  char *buf;
  size_t len, off;
} SendJob;

static gboolean send_more(gint fd, GIOCondition cond, gpointer d) {
  (void)cond;
  SendJob *j = d;
  while (j->off < j->len) {
    ssize_t w = write(fd, j->buf + j->off, j->len - j->off);
    if (w > 0) {
      j->off += (size_t)w;
      continue;
    }
    if (w < 0 && errno == EINTR)
      continue;
    if (w < 0 && errno == EAGAIN)
      return G_SOURCE_CONTINUE; /* wait until the reader drains the pipe */
    break;                      /* EPIPE etc.: the paste target went away */
  }
  close(fd);
  explicit_bzero(j->buf, j->len);
  g_free(j->buf);
  g_free(j);
  return G_SOURCE_REMOVE;
}

static void dc_send(void *d, struct wl_proxy *src, const char *mime,
                    int32_t fd) {
  (void)d;
  if (src != dc_source || !clip_text) {
    close(fd);
    return;
  }
  const char *data =
      strcmp(mime, "x-kde-passwordManagerHint") == 0 ? "secret" : clip_text;
  SendJob *j = g_new0(SendJob, 1);
  j->fd = fd;
  j->len = strlen(data);
  j->buf = g_memdup2(data, j->len + 1);
  g_unix_set_fd_nonblocking(fd, TRUE, NULL);
  if (send_more(fd, G_IO_OUT, j) == G_SOURCE_CONTINUE)
    g_unix_fd_add(fd, G_IO_OUT | G_IO_ERR | G_IO_HUP, send_more, j);
}

static void dc_cancelled(void *d, struct wl_proxy *src) {
  (void)d;
  wl_proxy_marshal_flags(src, 1, NULL, wl_proxy_get_version(src),
                         WL_MARSHAL_FLAG_DESTROY);
  if (src == dc_source) {
    dc_source = NULL;
    clip_clear(NULL, NULL);
  }
}
static const DcSourceListener dc_source_listener = {dc_send, dc_cancelled};

static void wl_flush(void) {
  GdkDisplay *dpy = gdk_display_get_default();
  if (GDK_IS_WAYLAND_DISPLAY(dpy))
    wl_display_flush(gdk_wayland_display_get_wl_display(dpy));
}

static void dc_start(GdkDisplay *dpy) {
  if (!dc_mgr)
    return;
  struct wl_seat *seat =
      gdk_wayland_seat_get_wl_seat(gdk_display_get_default_seat(dpy));
  if (!seat)
    return;
  dc_device =
      wl_proxy_marshal_flags(dc_mgr, 1, &zwlr_data_control_device_v1_interface,
                             wl_proxy_get_version(dc_mgr), 0, NULL, seat);
  wl_proxy_add_listener(dc_device, (void (**)(void))&dc_device_listener, NULL);
}

static gboolean dc_copy(const char *text, gboolean secret) {
  if (!dc_mgr || !dc_device)
    return FALSE;
  static const char *const mimes[] = {"text/plain;charset=utf-8", "text/plain",
                                      "UTF8_STRING", "STRING", "TEXT"};
  struct wl_proxy *src =
      wl_proxy_marshal_flags(dc_mgr, 0, &zwlr_data_control_source_v1_interface,
                             wl_proxy_get_version(dc_mgr), 0, NULL);
  wl_proxy_add_listener(src, (void (**)(void))&dc_source_listener, NULL);
  for (size_t i = 0; i < G_N_ELEMENTS(mimes); i++)
    wl_proxy_marshal_flags(src, 0, NULL, 1, 0, mimes[i]);
  if (secret)
    wl_proxy_marshal_flags(src, 0, NULL, 1, 0, "x-kde-passwordManagerHint");

  /* The previous source gets "cancelled" later; it is no longer dc_source by
   * then, so it is only destroyed. Wipe its text now. */
  char *old = clip_text;
  clip_text = g_strdup(text);
  clip_secret = secret;
  wipe_free(old);
  dc_source = src;
  wl_proxy_marshal_flags(dc_device, 0, NULL, wl_proxy_get_version(dc_device), 0,
                         src);
  wl_flush();
  return TRUE;
}

/* Fallback for sessions without data-control (needs a recent input event). */
static gboolean gtk_copy(const char *text, gboolean secret) {
  GtkTargetList *tl = gtk_target_list_new(NULL, 0);
  gtk_target_list_add_text_targets(tl, 0);
  if (secret)
    gtk_target_list_add(
        tl, gdk_atom_intern_static_string("x-kde-passwordManagerHint"), 0, 1);
  int n = 0;
  GtkTargetEntry *t = gtk_target_table_new_from_list(tl, &n);

  char *old = clip_text;
  clip_text = NULL;
  char *copy = g_strdup(text);
  gboolean ok =
      gtk_clipboard_set_with_data(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), t,
                                  (guint)n, clip_get, clip_clear, NULL);
  wipe_free(old);
  if (ok) {
    clip_text = copy;
    clip_secret = secret;
  } else {
    wipe_free(copy);
  }
  gtk_target_table_free(t, n);
  gtk_target_list_unref(tl);
  return ok;
}

static gboolean clip_expire(gpointer d) {
  (void)d;
  clip_timer = 0;
  if (!clip_text || !clip_secret)
    return G_SOURCE_REMOVE;
  if (dc_source && dc_device) {
    /* Empty selection: our source is cancelled. Klipper then puts its newest
     * (non-secret) history entry back. */
    wl_proxy_marshal_flags(dc_device, 0, NULL, wl_proxy_get_version(dc_device),
                           0, NULL);
    wl_flush();
  } else {
    gtk_clipboard_clear(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD));
  }
  /* Even if the compositor ignores the request, stop serving the secret. */
  wipe_free(clip_text);
  clip_text = NULL;
  clip_secret = FALSE;
  return G_SOURCE_REMOVE;
}

static gboolean copy_item(guint idx) {
  if (idx >= items->len)
    return FALSE;
  Item *it = items->pdata[idx];
  gboolean ok = dc_copy(it->text, it->secret) || gtk_copy(it->text, it->secret);
  if (clip_timer) {
    g_source_remove(clip_timer);
    clip_timer = 0;
  }
  if (ok && it->secret)
    clip_timer = g_timeout_add_seconds(SECRET_SECS, clip_expire, NULL);
  return ok;
}

/* ---- Blur ---- */
static void blur_release(void) {
  if (blur_obj) {
    wl_proxy_marshal_flags(blur_obj, 2, NULL, 1, WL_MARSHAL_FLAG_DESTROY);
    blur_obj = NULL;
  }
  if (blur_region) {
    wl_region_destroy(blur_region);
    blur_region = NULL;
  }
  blur_surface = NULL;
}

static void blur_apply(void) {
  GdkWindow *gw = gtk_widget_get_window(win);
  if (!gw || !GDK_IS_WAYLAND_WINDOW(gw))
    return;
  if (!blur_mgr || !wl_comp) {
    static gboolean warned;
    if (!warned)
      g_message("velloreg: KWin blur is not available (is the Blur desktop "
                "effect enabled?)");
    warned = TRUE;
    return;
  }
  struct wl_surface *surf = gdk_wayland_window_get_wl_surface(gw);
  if (!surf)
    return;

  /* One blur object per surface; a retry only refreshes its region. */
  if (blur_obj && blur_surface != surf)
    blur_release();
  if (!blur_obj) {
    blur_obj = wl_proxy_marshal_flags(blur_mgr, 0, &org_kde_kwin_blur_interface,
                                      1, 0, NULL, surf);
    blur_surface = surf;
  }

  int w = gdk_window_get_width(gw);
  int h = gdk_window_get_height(gw);
  if (blur_region)
    wl_region_destroy(blur_region);
  /* Rounded-rect region, one row at a time in the corners. */
  blur_region = wl_compositor_create_region(wl_comp);
  for (int y = 0; y < RADIUS; y++) {
    double dy = RADIUS - y - 0.5;
    int inset = (int)ceil(RADIUS - sqrt(RADIUS * RADIUS - dy * dy));
    wl_region_add(blur_region, inset, y, w - 2 * inset, 1);
    wl_region_add(blur_region, inset, h - 1 - y, w - 2 * inset, 1);
  }
  wl_region_add(blur_region, 0, RADIUS, w, h - 2 * RADIUS);

  wl_proxy_marshal_flags(blur_obj, 1, NULL, 1, 0, blur_region);
  wl_proxy_marshal_flags(blur_obj, 0, NULL, 1, 0);
  gtk_widget_queue_draw(win); /* force a surface commit */
}

static gboolean on_map(GtkWidget *w, GdkEvent *e, gpointer d) {
  (void)w;
  (void)e;
  (void)d;
  blur_apply();
  return FALSE;
}

static gboolean on_unmap(GtkWidget *w, GdkEvent *e, gpointer d) {
  (void)w;
  (void)e;
  (void)d;
  blur_release();
  return FALSE;
}

static gboolean on_draw(GtkWidget *w, cairo_t *cr, gpointer d) {
  (void)w;
  (void)d;
  cairo_save(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba(cr, 0, 0, 0, 0);
  cairo_paint(cr);
  cairo_restore(cr);
  return FALSE;
}

/* map-event can arrive before KWin has configured the new layer surface;
 * refresh the blur once the first frames are out. */
static gboolean blur_retry_cb(gpointer d) {
  (void)d;
  blur_retry = 0;
  if (gtk_widget_get_mapped(win))
    blur_apply();
  return G_SOURCE_REMOVE;
}

/* ---- Popup placement and toggling ---- */
static void place_popup(int x, int y, gboolean have_pos) {
  if (!gtk_layer_is_supported())
    return;
  GdkDisplay *dpy = gdk_display_get_default();
  GdkMonitor *mon = have_pos ? gdk_display_get_monitor_at_point(dpy, x, y)
                             : gdk_display_get_primary_monitor(dpy);
  if (!mon)
    mon = gdk_display_get_monitor(dpy, 0);
  if (!mon)
    return;
  GdkRectangle g;
  gdk_monitor_get_geometry(mon, &g);
  gtk_layer_set_monitor(GTK_WINDOW(win), mon);

  gboolean top = !have_pos || (y - g.y) < g.height / 2;
  gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, top);
  gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM, !top);
  gtk_layer_set_margin(
      GTK_WINDOW(win),
      top ? GTK_LAYER_SHELL_EDGE_TOP : GTK_LAYER_SHELL_EDGE_BOTTOM, popup_gap);

  if (have_pos) {
    int left = x - g.x - WIN_W / 2;
    if (left > g.width - WIN_W - 8)
      left = g.width - WIN_W - 8;
    if (left < 8)
      left = 8;
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);
    gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, left);
  } else {
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, FALSE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, 8);
  }
}

static void clear_editor_fields(void) {
  gtk_entry_set_text(GTK_ENTRY(ed_pass), "");
  gtk_entry_set_text(GTK_ENTRY(ed_name), "");
  gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(ed_text)), "",
                           -1);
  g_clear_pointer(&edit_orig_label, g_free);
}

static void show_popup(int x, int y, gboolean have_pos) {
  if (have_pos) {
    last_x = x;
    last_y = y;
  } else if (last_x >= 0) {
    x = last_x;
    y = last_y;
    have_pos = TRUE;
  }
  if (reload_pending || disk_changed())
    store_reload();
  place_popup(x, y, have_pos);
  gtk_entry_set_text(GTK_ENTRY(search), "");
  gtk_stack_set_visible_child_name(GTK_STACK(stack), "list");
  gtk_list_box_unselect_all(GTK_LIST_BOX(listbox));
  update_status();
  gtk_widget_show(win);
  gtk_window_present(GTK_WINDOW(win));
  gtk_widget_grab_focus(search);
  if (blur_retry)
    g_source_remove(blur_retry);
  blur_retry = g_timeout_add(150, blur_retry_cb, NULL);
}

static void hide_popup(void) {
  if (!gtk_widget_get_visible(win))
    return;
  clear_editor_fields(); /* never keep a typed secret around */
  gtk_widget_hide(win);
  last_hide = g_get_monotonic_time();
}

static void toggle_popup(int x, int y, gboolean have_pos) {
  if (gtk_widget_get_visible(win)) {
    hide_popup();
    return;
  }
  /* Clicking the tray icon steals focus (closing us) before Activate lands. */
  if (g_get_monotonic_time() - last_hide < 350 * 1000)
    return;
  show_popup(x, y, have_pos);
}

static gboolean on_focus_out(GtkWidget *w, GdkEvent *e, gpointer d) {
  (void)w;
  (void)e;
  (void)d;
  hide_popup();
  return FALSE;
}

/* ---- List ---- */
static const char *first_line(const char *s, char **owned) {
  const char *nl = strchr(s, '\n');
  if (!nl) {
    *owned = NULL;
    return s;
  }
  *owned = g_strndup(s, (gsize)(nl - s));
  return *owned;
}

static void open_editor(int idx);

static guint row_index(GtkWidget *w) {
  return GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(w), "idx"));
}

static void on_edit(GtkButton *b, gpointer d) {
  (void)d;
  open_editor((int)row_index(GTK_WIDGET(b)));
}

static gboolean disarm_delete(gpointer d) {
  (void)d;
  armed_timer = 0;
  armed_delete = -1;
  rebuild_list();
  return G_SOURCE_REMOVE;
}

/* Delete needs a second click within 3 s. */
static void on_delete(GtkButton *b, gpointer d) {
  (void)d;
  guint i = row_index(GTK_WIDGET(b));
  if (i >= items->len)
    return;
  if (armed_delete != (int)i) {
    armed_delete = (int)i;
    gtk_style_context_add_class(gtk_widget_get_style_context(GTK_WIDGET(b)),
                                "armed");
    gtk_widget_set_tooltip_text(GTK_WIDGET(b), "click again to delete");
    flash("click again to delete");
    if (armed_timer)
      g_source_remove(armed_timer);
    armed_timer = g_timeout_add_seconds(3, disarm_delete, NULL);
    return;
  }
  if (armed_timer) {
    g_source_remove(armed_timer);
    armed_timer = 0;
  }
  armed_delete = -1;
  if (!store_ready_for_change())
    return;
  g_ptr_array_remove_index(items, i);
  store_save();
  rebuild_list();
}

static void on_move(GtkButton *b, gpointer d) {
  guint i = row_index(GTK_WIDGET(b));
  int dir = GPOINTER_TO_INT(d);
  if (gtk_entry_get_text(GTK_ENTRY(search))[0]) {
    flash("clear the search to reorder");
    return;
  }
  if (!store_ready_for_change())
    return;
  guint j = (guint)((int)i + dir);
  if (i >= items->len || j >= items->len)
    return;
  gpointer tmp = items->pdata[i];
  items->pdata[i] = items->pdata[j];
  items->pdata[j] = tmp;
  store_save();
  rebuild_list();
  GtkListBoxRow *r =
      gtk_list_box_get_row_at_index(GTK_LIST_BOX(listbox), (int)j);
  if (r)
    gtk_list_box_select_row(GTK_LIST_BOX(listbox), r);
}

static GtkWidget *action_button(const char *icon, const char *tip, guint idx,
                                GCallback cb, gpointer data) {
  GtkWidget *b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);
  gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
  gtk_widget_set_tooltip_text(b, tip);
  gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
  gtk_widget_set_can_focus(b, FALSE);
  g_object_set_data(G_OBJECT(b), "idx", GUINT_TO_POINTER(idx));
  g_signal_connect(b, "clicked", cb, data);
  return b;
}

/* Actions exist (and can be clicked) only while the row is hovered/selected. */
static void on_row_state(GtkWidget *row, GtkStateFlags old, gpointer acts) {
  (void)old;
  GtkStateFlags f = gtk_widget_get_state_flags(row);
  gtk_widget_set_child_visible(
      GTK_WIDGET(acts),
      (f & (GTK_STATE_FLAG_PRELIGHT | GTK_STATE_FLAG_SELECTED)) != 0);
}

static GtkWidget *make_row(guint idx) {
  Item *it = items->pdata[idx];
  GtkWidget *row = gtk_list_box_row_new();
  g_object_set_data(G_OBJECT(row), "idx", GUINT_TO_POINTER(idx));

  GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  char *regname = g_strdup_printf("r%u", idx);
  GtkWidget *badge = gtk_label_new(regname);
  g_free(regname);
  gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
  GtkStyleContext *bsc = gtk_widget_get_style_context(badge);
  gtk_style_context_add_class(bsc, "reg");
  if (it->secret)
    gtk_style_context_add_class(bsc, "secret");
  gtk_box_pack_start(GTK_BOX(h), badge, FALSE, FALSE, 0);

  GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
  gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
  char *o1 = NULL, *o2 = NULL;
  const char *title = it->label[0] ? it->label
                      : it->secret ? "(unnamed)"
                                   : first_line(it->text, &o1);
  GtkWidget *tl = gtk_label_new(title);
  gtk_label_set_xalign(GTK_LABEL(tl), 0);
  gtk_label_set_ellipsize(GTK_LABEL(tl), PANGO_ELLIPSIZE_END);
  gtk_style_context_add_class(gtk_widget_get_style_context(tl), "title");
  gtk_box_pack_start(GTK_BOX(v), tl, FALSE, FALSE, 0);

  const char *prev = it->secret     ? "•••••••• · secret"
                     : it->label[0] ? first_line(it->text, &o2)
                                    : NULL;
  if (prev && prev[0]) {
    GtkWidget *pl = gtk_label_new(prev);
    gtk_label_set_xalign(GTK_LABEL(pl), 0);
    gtk_label_set_ellipsize(GTK_LABEL(pl), PANGO_ELLIPSIZE_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(pl), "preview");
    gtk_box_pack_start(GTK_BOX(v), pl, FALSE, FALSE, 0);
  }
  g_free(o1);
  g_free(o2);
  gtk_box_pack_start(GTK_BOX(h), v, TRUE, TRUE, 0);

  GtkWidget *acts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_style_context_add_class(gtk_widget_get_style_context(acts), "actions");
  gtk_box_pack_start(GTK_BOX(acts),
                     action_button("go-up", "move up", idx, G_CALLBACK(on_move),
                                   GINT_TO_POINTER(-1)),
                     FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(acts),
                     action_button("go-down", "move down", idx,
                                   G_CALLBACK(on_move), GINT_TO_POINTER(1)),
                     FALSE, FALSE, 0);
  gtk_box_pack_start(
      GTK_BOX(acts),
      action_button("document-edit", "edit", idx, G_CALLBACK(on_edit), NULL),
      FALSE, FALSE, 0);
  gtk_box_pack_start(
      GTK_BOX(acts),
      action_button("edit-delete", "delete", idx, G_CALLBACK(on_delete), NULL),
      FALSE, FALSE, 0);
  gtk_box_pack_end(GTK_BOX(h), acts, FALSE, FALSE, 0);

  gtk_container_add(GTK_CONTAINER(row), h);
  gtk_widget_show_all(row);
  gtk_widget_set_child_visible(acts, FALSE);
  g_signal_connect(row, "state-flags-changed", G_CALLBACK(on_row_state), acts);
  return row;
}

static void rebuild_list(void) {
  GList *kids = gtk_container_get_children(GTK_CONTAINER(listbox));
  for (GList *l = kids; l; l = l->next)
    gtk_widget_destroy(l->data);
  g_list_free(kids);
  for (guint i = 0; i < items->len; i++)
    gtk_container_add(GTK_CONTAINER(listbox), make_row(i));

  char *msg =
      store_broken
          ? g_strdup_printf("~/.velloreg has a problem:\n%s.\n\nfix the file; "
                            "nothing will be overwritten.",
                            store_error ? store_error : "erro desconhecido")
          : g_strdup("no registers yet.\nclick + to store "
                     "r0.");
  gtk_label_set_text(GTK_LABEL(placeholder), msg);
  g_free(msg);
  update_status();
}

static gboolean filter_row(GtkListBoxRow *row, gpointer d) {
  (void)d;
  const char *q = gtk_entry_get_text(GTK_ENTRY(search));
  if (!q[0])
    return TRUE;
  guint idx = row_index(GTK_WIDGET(row));
  if (idx >= items->len)
    return FALSE;
  Item *it = items->pdata[idx];
  char *nq = g_utf8_casefold(q, -1);
  char *nl = g_utf8_casefold(it->label, -1);
  char *reg = g_strdup_printf("r%u", idx);
  gboolean hit = strstr(nl, nq) != NULL || g_strcmp0(reg, nq) == 0;
  if (!hit && !it->secret) { /* never search inside secrets */
    char *nt = g_utf8_casefold(it->text, -1);
    hit = strstr(nt, nq) != NULL;
    g_free(nt);
  }
  g_free(reg);
  g_free(nq);
  g_free(nl);
  return hit;
}

static void on_search_changed(GtkSearchEntry *e, gpointer d) {
  (void)e;
  (void)d;
  gtk_list_box_invalidate_filter(GTK_LIST_BOX(listbox));
  update_status();
}

static GtkListBoxRow *first_visible_row(void) {
  /* search-changed is delayed; filter against what is typed right now. */
  gtk_list_box_invalidate_filter(GTK_LIST_BOX(listbox));
  for (int i = 0;; i++) {
    GtkListBoxRow *r = gtk_list_box_get_row_at_index(GTK_LIST_BOX(listbox), i);
    if (!r)
      return NULL;
    if (gtk_widget_get_child_visible(GTK_WIDGET(r)))
      return r;
  }
}

static void on_row_activated(GtkListBox *lb, GtkListBoxRow *row, gpointer d) {
  (void)lb;
  (void)d;
  copy_item(row_index(GTK_WIDGET(row)));
  hide_popup();
}

static void on_search_activate(GtkEntry *e, gpointer d) {
  (void)e;
  (void)d;
  GtkListBoxRow *r = first_visible_row();
  if (r)
    on_row_activated(GTK_LIST_BOX(listbox), r, NULL);
}

/* ---- Editor ---- */
static void on_secret_toggled(GtkToggleButton *t, gpointer d) {
  (void)d;
  gboolean s = gtk_toggle_button_get_active(t);
  GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(ed_text));
  if (s) { /* move already typed text into the password field */
    GtkTextIter a, b;
    gtk_text_buffer_get_bounds(buf, &a, &b);
    char *t2 = gtk_text_buffer_get_text(buf, &a, &b, FALSE);
    if (t2[0] && !gtk_entry_get_text(GTK_ENTRY(ed_pass))[0])
      gtk_entry_set_text(GTK_ENTRY(ed_pass), t2);
    wipe_free(t2);
    gtk_text_buffer_set_text(buf, "", -1);
  }
  gtk_stack_set_visible_child_name(GTK_STACK(ed_content), s ? "pass" : "text");
}

static void open_editor(int idx) {
  editing = idx;
  Item *it = (idx >= 0 && (guint)idx < items->len) ? items->pdata[idx] : NULL;
  g_clear_pointer(&edit_orig_label, g_free);
  edit_orig_label = g_strdup(it ? it->label : "");
  edit_orig_secret = it ? it->secret : FALSE;

  char *title = it ? g_strdup_printf("edit r%d", idx)
                   : g_strdup_printf("new register · r%u", items->len);
  gtk_label_set_text(GTK_LABEL(ed_title), title);
  g_free(title);
  gtk_entry_set_text(GTK_ENTRY(ed_name), it ? it->label : "");
  GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(ed_text));
  gtk_text_buffer_set_text(buf, it && !it->secret ? it->text : "", -1);
  gtk_entry_set_text(GTK_ENTRY(ed_pass), it && it->secret ? it->text : "");
  gtk_entry_set_visibility(GTK_ENTRY(ed_pass), FALSE);
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ed_secret), it && it->secret);
  gtk_stack_set_visible_child_name(GTK_STACK(ed_content),
                                   it && it->secret ? "pass" : "text");
  gtk_label_set_text(GTK_LABEL(ed_error), "");
  gtk_stack_set_visible_child_name(GTK_STACK(stack), "edit");
  gtk_widget_grab_focus(ed_name);
}

static void on_add(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  open_editor(-1);
}

static void close_editor(void) {
  clear_editor_fields();
  gtk_stack_set_visible_child_name(GTK_STACK(stack), "list");
  gtk_widget_grab_focus(search);
  if (reload_pending || disk_changed())
    store_reload();
}

static void on_cancel(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  close_editor();
}

static void on_save(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  gboolean secret = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(ed_secret));
  const char *name = gtk_entry_get_text(GTK_ENTRY(ed_name));
  char *content;
  if (secret) {
    content = g_strdup(gtk_entry_get_text(GTK_ENTRY(ed_pass)));
  } else {
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(ed_text));
    GtkTextIter a, z;
    gtk_text_buffer_get_bounds(buf, &a, &z);
    content = gtk_text_buffer_get_text(buf, &a, &z, FALSE);
  }
  const char *problem = NULL;
  if (!content[0])
    problem = "the content is empty.";
  else if (secret && !name[0])
    problem = "give the secret register a name.";
  else if (store_broken)
    problem = "~/.velloreg has a problem; nothing was saved.";
  if (problem) {
    gtk_label_set_text(GTK_LABEL(ed_error), problem);
    wipe_free(content);
    return;
  }

  /* Pick up outside edits first; if the register we were editing changed
   * underneath us, keep the user's text as a new register instead. */
  gboolean as_new = FALSE;
  if (reload_pending || disk_changed()) {
    store_reload();
    if (store_broken) {
      gtk_label_set_text(GTK_LABEL(ed_error),
                         "~/.velloreg has a problem now; nothing was saved.");
      wipe_free(content);
      return;
    }
    if (editing >= 0) {
      Item *cur = (guint)editing < items->len ? items->pdata[editing] : NULL;
      if (!cur || g_strcmp0(cur->label, edit_orig_label) != 0 ||
          cur->secret != edit_orig_secret) {
        editing = -1;
        as_new = TRUE;
      }
    }
  }

  Item *it;
  if (editing >= 0 && (guint)editing < items->len) {
    it = items->pdata[editing];
    g_free(it->label);
    wipe_free(it->text);
  } else {
    it = g_new0(Item, 1);
    g_ptr_array_add(items, it);
  }
  it->label = g_strdup(name);
  it->text = content;
  it->secret = secret;
  gboolean ok = store_save();
  rebuild_list();
  close_editor();
  if (!ok)
    flash("could not save ~/.velloreg");
  else if (as_new)
    flash("original changed on disk: saved as new");
}

static gboolean on_key(GtkWidget *w, GdkEventKey *ev, gpointer d) {
  (void)w;
  (void)d;
  if (ev->keyval == GDK_KEY_Escape) {
    if (editor_open())
      close_editor();
    else
      hide_popup();
    return TRUE;
  }
  if (!editor_open() && gtk_widget_has_focus(search) &&
      (ev->keyval == GDK_KEY_Down || ev->keyval == GDK_KEY_KP_Down)) {
    GtkListBoxRow *r = first_visible_row();
    if (r) {
      gtk_list_box_select_row(GTK_LIST_BOX(listbox), r);
      gtk_widget_grab_focus(GTK_WIDGET(r));
    }
    return TRUE;
  }
  return FALSE;
}

/* ---- Look: Dracula palette, Velloware identity ---- */
static const char css[] =
    "window.velloreg { background-color: transparent; }\n"
    ".vr-frame { background-color: rgba(40,42,54,0.62); color: #f8f8f2;"
    "  border-radius: 12px; border: 1px solid rgba(189,147,249,0.30);"
    "  padding: 8px; }\n"
    ".vr-frame list, .vr-frame list row, .vr-frame scrolledwindow,"
    ".vr-frame viewport, .vr-frame stack, .vr-frame textview,"
    ".vr-frame textview text { background-color: transparent; }\n"
    ".vr-frame list, .vr-frame scrolledwindow, .vr-frame viewport"
    "  { border: none; box-shadow: none; }\n"
    ".vr-frame entry, .vr-frame .editbox { background-color: "
    "rgba(25,26,33,0.55);"
    "  color: #f8f8f2; border: 1px solid rgba(98,114,164,0.55);"
    "  border-radius: 6px; box-shadow: none; caret-color: #ff79c6; }\n"
    ".vr-frame entry:focus { border-color: #bd93f9; }\n"
    ".vr-frame .editbox { padding: 6px; }\n"
    ".vr-frame list row { border-radius: 8px; padding: 6px 8px;"
    "  margin: 1px 0; color: #f8f8f2; }\n"
    ".vr-frame list row:hover { background-color: rgba(189,147,249,0.14); }\n"
    ".vr-frame list row:selected, .vr-frame list row:selected:focus"
    "  { background-color: rgba(189,147,249,0.30); }\n"
    ".vr-frame .reg { font-family: monospace; font-weight: bold;"
    "  color: #bd93f9; background-color: rgba(189,147,249,0.13);"
    "  border-radius: 5px; padding: 2px 6px; min-width: 22px; }\n"
    ".vr-frame .reg.secret { color: #ff79c6;"
    "  background-color: rgba(255,121,198,0.13); }\n"
    ".vr-frame .title { font-weight: bold; }\n"
    ".vr-frame .preview { color: #8b97c6; font-family: monospace;"
    "  font-size: smaller; }\n"
    ".vr-frame .actions button { min-width: 24px; min-height: 24px;"
    "  padding: 2px; border-radius: 5px; }\n"
    ".vr-frame .actions button.armed { background-image: none;"
    "  background-color: rgba(255,85,85,0.45); }\n"
    ".vr-frame .placeholder { color: #8b97c6; font-family: monospace;"
    "  padding: 40px 12px; }\n"
    ".vr-frame .heading { font-family: monospace; font-weight: bold;"
    "  color: #bd93f9; margin: 4px 2px 8px 2px; }\n"
    ".vr-frame .footer { font-family: monospace; font-size: smaller;"
    "  color: #6272a4; padding-top: 6px; margin-top: 6px;"
    "  border-top: 1px solid rgba(98,114,164,0.28); }\n"
    ".vr-frame .footer .warn { color: #ffb86c; }\n"
    ".vr-frame .vr-error { color: #ff5555; }\n"
    ".vr-frame button.suggested-action { background-image: none;"
    "  background-color: #bd93f9; color: #282a36; border-color: #bd93f9; }\n"
    ".vr-frame check:checked { background-image: none;"
    "  background-color: #ff79c6; border-color: #ff79c6; }\n";

static void load_css(void) {
  GtkCssProvider *p = gtk_css_provider_new();
  GError *err = NULL;
  if (!gtk_css_provider_load_from_data(p, css, -1, &err)) {
    g_warning("velloreg: CSS error: %s", err->message);
    g_error_free(err);
  }
  gtk_style_context_add_provider_for_screen(
      gdk_screen_get_default(), GTK_STYLE_PROVIDER(p),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref(p);
}

static GtkWidget *flat_icon_button(const char *icon, const char *tip,
                                   GCallback cb) {
  GtkWidget *b =
      gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_SMALL_TOOLBAR);
  gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
  gtk_widget_set_tooltip_text(b, tip);
  g_signal_connect(b, "clicked", cb, NULL);
  return b;
}

static void build_window(void) {
  win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_application(GTK_WINDOW(win), app);
  gtk_window_set_title(GTK_WINDOW(win), APP_NAME);
  gtk_window_set_icon_name(GTK_WINDOW(win), APP_NAME);
  gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
  gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
  gtk_window_set_skip_taskbar_hint(GTK_WINDOW(win), TRUE);
  gtk_window_set_skip_pager_hint(GTK_WINDOW(win), TRUE);
  gtk_style_context_add_class(gtk_widget_get_style_context(win), "velloreg");
  GdkVisual *vis = gdk_screen_get_rgba_visual(gtk_widget_get_screen(win));
  if (vis)
    gtk_widget_set_visual(win, vis);
  gtk_widget_set_app_paintable(win, TRUE);

  if (gtk_layer_is_supported()) {
    gtk_layer_init_for_window(GTK_WINDOW(win));
    gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_namespace(GTK_WINDOW(win), APP_NAME);
    gtk_layer_set_keyboard_mode(GTK_WINDOW(win),
                                GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
  }

  GtkWidget *frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_style_context_add_class(gtk_widget_get_style_context(frame), "vr-frame");
  gtk_widget_set_size_request(frame, WIN_W, WIN_H);
  gtk_container_add(GTK_CONTAINER(win), frame);

  stack = gtk_stack_new();
  gtk_stack_set_transition_type(GTK_STACK(stack),
                                GTK_STACK_TRANSITION_TYPE_CROSSFADE);
  gtk_box_pack_start(GTK_BOX(frame), stack, TRUE, TRUE, 0);

  /* Page: list */
  GtkWidget *lp = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
  search = gtk_search_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(search), "search registers…");
  gtk_box_pack_start(GTK_BOX(hdr), search, TRUE, TRUE, 0);
  gtk_box_pack_start(
      GTK_BOX(hdr),
      flat_icon_button("list-add", "store a new register", G_CALLBACK(on_add)),
      FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(lp), hdr, FALSE, FALSE, 0);

  GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_NEVER,
                                 GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(sw), GTK_SHADOW_NONE);
  listbox = gtk_list_box_new();
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(listbox), GTK_SELECTION_SINGLE);
  gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(listbox), TRUE);
  gtk_list_box_set_filter_func(GTK_LIST_BOX(listbox), filter_row, NULL, NULL);
  placeholder = gtk_label_new("");
  gtk_label_set_justify(GTK_LABEL(placeholder), GTK_JUSTIFY_CENTER);
  gtk_label_set_line_wrap(GTK_LABEL(placeholder), TRUE);
  gtk_style_context_add_class(gtk_widget_get_style_context(placeholder),
                              "placeholder");
  gtk_widget_show(placeholder);
  gtk_list_box_set_placeholder(GTK_LIST_BOX(listbox), placeholder);
  gtk_container_add(GTK_CONTAINER(sw), listbox);
  gtk_box_pack_start(GTK_BOX(lp), sw, TRUE, TRUE, 0);
  gtk_stack_add_named(GTK_STACK(stack), lp, "list");

  g_signal_connect(search, "search-changed", G_CALLBACK(on_search_changed),
                   NULL);
  g_signal_connect(search, "activate", G_CALLBACK(on_search_activate), NULL);
  g_signal_connect(listbox, "row-activated", G_CALLBACK(on_row_activated),
                   NULL);

  /* Page: editor */
  GtkWidget *ep = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  ed_title = gtk_label_new("");
  gtk_label_set_xalign(GTK_LABEL(ed_title), 0);
  gtk_style_context_add_class(gtk_widget_get_style_context(ed_title),
                              "heading");
  gtk_box_pack_start(GTK_BOX(ep), ed_title, FALSE, FALSE, 0);

  ed_name = gtk_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(ed_name), "name (e.g. work email)");
  gtk_box_pack_start(GTK_BOX(ep), ed_name, FALSE, FALSE, 0);

  ed_content = gtk_stack_new();
  GtkWidget *tsw = gtk_scrolled_window_new(NULL, NULL);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(tsw), GTK_POLICY_NEVER,
                                 GTK_POLICY_AUTOMATIC);
  gtk_style_context_add_class(gtk_widget_get_style_context(tsw), "editbox");
  ed_text = gtk_text_view_new();
  gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(ed_text), GTK_WRAP_WORD_CHAR);
  gtk_text_view_set_monospace(GTK_TEXT_VIEW(ed_text), TRUE);
  gtk_container_add(GTK_CONTAINER(tsw), ed_text);
  gtk_stack_add_named(GTK_STACK(ed_content), tsw, "text");
  GtkWidget *pbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  ed_pass = gtk_entry_new();
  gtk_entry_set_visibility(GTK_ENTRY(ed_pass), FALSE);
  gtk_entry_set_input_purpose(GTK_ENTRY(ed_pass), GTK_INPUT_PURPOSE_PASSWORD);
  gtk_entry_set_placeholder_text(GTK_ENTRY(ed_pass), "password / secret");
  gtk_box_pack_start(GTK_BOX(pbox), ed_pass, FALSE, FALSE, 0);
  gtk_stack_add_named(GTK_STACK(ed_content), pbox, "pass");
  gtk_box_pack_start(GTK_BOX(ep), ed_content, TRUE, TRUE, 0);

  ed_secret = gtk_check_button_new_with_label(
      "secret: hidden, kept out of Klipper history, cleared after 30 s");
  gtk_label_set_line_wrap(GTK_LABEL(gtk_bin_get_child(GTK_BIN(ed_secret))),
                          TRUE);
  g_signal_connect(ed_secret, "toggled", G_CALLBACK(on_secret_toggled), NULL);
  gtk_box_pack_start(GTK_BOX(ep), ed_secret, FALSE, FALSE, 0);

  ed_error = gtk_label_new("");
  gtk_label_set_xalign(GTK_LABEL(ed_error), 0);
  gtk_label_set_line_wrap(GTK_LABEL(ed_error), TRUE);
  gtk_style_context_add_class(gtk_widget_get_style_context(ed_error),
                              "vr-error");
  gtk_box_pack_start(GTK_BOX(ep), ed_error, FALSE, FALSE, 0);

  GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_halign(btns, GTK_ALIGN_END);
  GtkWidget *bc = gtk_button_new_with_label("cancel");
  GtkWidget *bs = gtk_button_new_with_label("save");
  gtk_style_context_add_class(gtk_widget_get_style_context(bs),
                              "suggested-action");
  g_signal_connect(bc, "clicked", G_CALLBACK(on_cancel), NULL);
  g_signal_connect(bs, "clicked", G_CALLBACK(on_save), NULL);
  gtk_box_pack_start(GTK_BOX(btns), bc, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(btns), bs, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(ep), btns, FALSE, FALSE, 0);
  gtk_stack_add_named(GTK_STACK(stack), ep, "edit");

  /* Footer: wordmark + status */
  GtkWidget *foot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_style_context_add_class(gtk_widget_get_style_context(foot), "footer");
  GtkWidget *brand = gtk_label_new(NULL);
  gtk_label_set_markup(GTK_LABEL(brand),
                       "<span foreground='#bd93f9' weight='bold'>vello</span>"
                       "<span foreground='#f8f8f2' weight='bold'>reg</span>"
                       "<span foreground='#ff79c6'>_</span>");
  gtk_box_pack_start(GTK_BOX(foot), brand, FALSE, FALSE, 0);
  status_lbl = gtk_label_new("");
  gtk_label_set_ellipsize(GTK_LABEL(status_lbl), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign(GTK_LABEL(status_lbl), 1);
  gtk_box_pack_end(GTK_BOX(foot), status_lbl, TRUE, TRUE, 0);
  gtk_box_pack_end(GTK_BOX(frame), foot, FALSE, FALSE, 0);

  g_signal_connect(win, "draw", G_CALLBACK(on_draw), NULL);
  g_signal_connect(win, "map-event", G_CALLBACK(on_map), NULL);
  g_signal_connect(win, "unmap-event", G_CALLBACK(on_unmap), NULL);
  g_signal_connect(win, "focus-out-event", G_CALLBACK(on_focus_out), NULL);
  g_signal_connect(win, "key-press-event", G_CALLBACK(on_key), NULL);
  g_signal_connect(win, "delete-event", G_CALLBACK(gtk_widget_hide_on_delete),
                   NULL);

  gtk_widget_show_all(frame);
  gtk_widget_realize(win);
}

/* ---- Tray icon (StatusNotifierItem) ---- */
static const char sni_xml[] =
    "<node><interface name='org.kde.StatusNotifierItem'>"
    "<property name='Category' type='s' access='read'/>"
    "<property name='Id' type='s' access='read'/>"
    "<property name='Title' type='s' access='read'/>"
    "<property name='Status' type='s' access='read'/>"
    "<property name='WindowId' type='i' access='read'/>"
    "<property name='IconName' type='s' access='read'/>"
    "<property name='IconThemePath' type='s' access='read'/>"
    "<property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
    "<property name='ItemIsMenu' type='b' access='read'/>"
    "<property name='Menu' type='o' access='read'/>"
    "<method name='ContextMenu'><arg name='x' type='i' direction='in'/>"
    "<arg name='y' type='i' direction='in'/></method>"
    "<method name='Activate'><arg name='x' type='i' direction='in'/>"
    "<arg name='y' type='i' direction='in'/></method>"
    "<method name='SecondaryActivate'><arg name='x' type='i' direction='in'/>"
    "<arg name='y' type='i' direction='in'/></method>"
    "<method name='Scroll'><arg name='delta' type='i' direction='in'/>"
    "<arg name='orientation' type='s' direction='in'/></method>"
    "<signal name='NewIcon'/><signal name='NewToolTip'/>"
    "<signal name='NewStatus'><arg type='s'/></signal>"
    "</interface></node>";

static char *sni_name;
static char *icon_dir;

/* Only toggles the popup: nothing on D-Bus ever exposes register contents. */
static void sni_method(GDBusConnection *c, const gchar *sender,
                       const gchar *path, const gchar *iface,
                       const gchar *method, GVariant *params,
                       GDBusMethodInvocation *inv, gpointer d) {
  (void)c;
  (void)sender;
  (void)path;
  (void)iface;
  (void)d;
  if (g_strcmp0(method, "Activate") == 0 ||
      g_strcmp0(method, "ContextMenu") == 0) {
    gint x, y;
    g_variant_get(params, "(ii)", &x, &y);
    toggle_popup(x, y, TRUE);
  }
  g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *sni_prop(GDBusConnection *c, const gchar *sender,
                          const gchar *path, const gchar *iface,
                          const gchar *prop, GError **err, gpointer d) {
  (void)c;
  (void)sender;
  (void)path;
  (void)iface;
  (void)err;
  (void)d;
  if (!g_strcmp0(prop, "Category"))
    return g_variant_new_string("SystemServices");
  if (!g_strcmp0(prop, "Id"))
    return g_variant_new_string(APP_NAME);
  if (!g_strcmp0(prop, "Title"))
    return g_variant_new_string(APP_NAME);
  if (!g_strcmp0(prop, "Status"))
    return g_variant_new_string("Active");
  if (!g_strcmp0(prop, "WindowId"))
    return g_variant_new_int32(0);
  if (!g_strcmp0(prop, "IconName"))
    return g_variant_new_string(TRAY_ICON);
  if (!g_strcmp0(prop, "IconThemePath"))
    return g_variant_new_string(icon_dir);
  if (!g_strcmp0(prop, "ItemIsMenu"))
    return g_variant_new_boolean(FALSE);
  if (!g_strcmp0(prop, "Menu"))
    return g_variant_new_object_path("/NO_DBUSMENU");
  if (!g_strcmp0(prop, "ToolTip"))
    return g_variant_new("(s@a(iiay)ss)", TRAY_ICON,
                         g_variant_new_array(G_VARIANT_TYPE("(iiay)"), NULL, 0),
                         APP_NAME, "pinned registers · click to open");
  return NULL;
}

static const GDBusInterfaceVTable sni_vtable = {
    sni_method, sni_prop, NULL, {0}};

static void watcher_appeared(GDBusConnection *c, const gchar *name,
                             const gchar *owner, gpointer d) {
  (void)name;
  (void)owner;
  (void)d;
  g_dbus_connection_call(
      c, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
      "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem",
      g_variant_new("(s)", sni_name), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL,
      NULL, NULL);
}

static void sni_start(GDBusConnection *c) {
  icon_dir = g_build_filename(g_get_user_data_dir(), "icons", NULL);
  GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(sni_xml, NULL);
  g_dbus_connection_register_object(c, "/StatusNotifierItem",
                                    info->interfaces[0], &sni_vtable, NULL,
                                    NULL, NULL);
  g_dbus_node_info_unref(info);
  sni_name = g_strdup_printf("org.kde.StatusNotifierItem-%d-1", (int)getpid());
  g_bus_own_name_on_connection(c, sni_name, G_BUS_NAME_OWNER_FLAGS_NONE, NULL,
                               NULL, NULL, NULL);
  /* Also re-registers when plasmashell restarts. */
  g_bus_watch_name_on_connection(c, "org.kde.StatusNotifierWatcher",
                                 G_BUS_NAME_WATCHER_FLAGS_NONE,
                                 watcher_appeared, NULL, NULL, NULL);
}

/* ---- Application ---- */
static void print_items(GPtrArray *list, GApplicationCommandLine *cl) {
  for (guint i = 0; i < list->len; i++) {
    Item *it = list->pdata[i];
    char *owned = NULL;
    const char *name = it->label[0] ? it->label
                       : it->secret ? "(unnamed)"
                                    : first_line(it->text, &owned);
    char *line = g_strdup_printf("r%u\t%s\t%s\n", i,
                                 it->secret ? "secret" : "text", name);
    if (cl)
      g_application_command_line_print(cl, "%s", line);
    else
      g_print("%s", line);
    g_free(line);
    g_free(owned);
  }
}

static void on_startup(GApplication *a, gpointer d) {
  (void)d;
  g_application_hold(a);

  GdkDisplay *dpy = gdk_display_get_default();
  if (GDK_IS_WAYLAND_DISPLAY(dpy)) {
    struct wl_display *wd = gdk_wayland_display_get_wl_display(dpy);
    struct wl_registry *reg = wl_display_get_registry(wd);
    wl_registry_add_listener(reg, &reg_listener, NULL);
    wl_display_roundtrip(wd);
    dc_start(dpy);
  }

  store_init();
  load_css();
  build_window();
  rebuild_list();

  GFile *f = g_file_new_for_path(store_path);
  GFileMonitor *mon =
      g_file_monitor_file(f, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
  if (mon)
    g_signal_connect(mon, "changed", G_CALLBACK(on_store_changed), NULL);
  g_object_unref(f);

  GDBusConnection *c = g_application_get_dbus_connection(a);
  if (c)
    sni_start(c);
}

#ifdef VELLOREG_TEST
/* Test hook (debug builds only): copy the Nth visible register. */
static gboolean test_activate(gpointer d) {
  int n = GPOINTER_TO_INT(d), k = 0;
  for (int i = 0;; i++) {
    GtkListBoxRow *r = gtk_list_box_get_row_at_index(GTK_LIST_BOX(listbox), i);
    if (!r)
      break;
    if (!gtk_widget_get_child_visible(GTK_WIDGET(r)))
      continue;
    if (k++ == n) {
      g_signal_emit_by_name(listbox, "row-activated", r);
      break;
    }
  }
  return G_SOURCE_REMOVE;
}

/* Test hook: drive the editor and delete buttons step by step. */
static GtkWidget *test_button(guint idx) {
  GtkWidget *b = gtk_button_new();
  g_object_set_data(G_OBJECT(b), "idx", GUINT_TO_POINTER(idx));
  return g_object_ref_sink(b);
}

static void test_step(const char *step) {
  /* at:X  margin:N  search:TEXT  select:N  new:NAME:SECRET  save  delN */
  char **a = g_strsplit(step, ":", 3);
  const char *cmd = a[0], *arg = a[0] ? a[1] : NULL;
  if (!g_strcmp0(cmd, "at") && arg) {
    show_popup((int)g_ascii_strtoll(arg, NULL, 10), 20, TRUE);
  } else if (!g_strcmp0(cmd, "margin") && arg) {
    popup_gap = (int)g_ascii_strtoll(arg, NULL, 10);
  } else if (!g_strcmp0(cmd, "search") && arg) {
    gtk_entry_set_text(GTK_ENTRY(search), arg);
    gtk_editable_set_position(GTK_EDITABLE(search), -1);
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(listbox));
    update_status();
  } else if (!g_strcmp0(cmd, "select") && arg) {
    GtkListBoxRow *r = gtk_list_box_get_row_at_index(
        GTK_LIST_BOX(listbox), (int)g_ascii_strtoll(arg, NULL, 10));
    if (r)
      gtk_list_box_select_row(GTK_LIST_BOX(listbox), r);
  } else if (!g_strcmp0(cmd, "new") && arg) {
    open_editor(-1);
    gtk_entry_set_text(GTK_ENTRY(ed_name), arg);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ed_secret), TRUE);
    gtk_entry_set_text(GTK_ENTRY(ed_pass), a[2] ? a[2] : "secret");
  } else if (!g_strcmp0(cmd, "save")) {
    on_save(NULL, NULL);
  } else if (cmd && g_str_has_prefix(cmd, "del")) {
    GtkWidget *b = test_button((guint)g_ascii_strtoull(cmd + 3, NULL, 10));
    on_delete(GTK_BUTTON(b), NULL);
    g_object_unref(b);
  }
  g_strfreev(a);
}
#endif

static gboolean first_cmdline = TRUE;

static int on_cmdline(GApplication *a, GApplicationCommandLine *cl,
                      gpointer d) {
  (void)d;
  GVariantDict *o = g_application_command_line_get_options_dict(cl);
  gboolean first = first_cmdline;
  first_cmdline = FALSE;

  if (g_variant_dict_contains(o, "quit")) {
    g_application_quit(a);
    return 0;
  }
  if (g_variant_dict_contains(o, "list")) {
    print_items(items, cl);
    return 0;
  }
#ifdef VELLOREG_TEST
  gint n = 0; /* 1-based: GApplication drops int options equal to 0 */
  if (g_variant_dict_lookup(o, "test-activate", "i", &n) && n >= 1) {
    show_popup(0, 0, FALSE);
    g_timeout_add(600, test_activate, GINT_TO_POINTER(n - 1));
    return 0;
  }
  const char *step = NULL;
  if (g_variant_dict_lookup(o, "test-step", "&s", &step)) {
    test_step(step);
    return 0;
  }
#endif
  if (g_variant_dict_contains(o, "toggle") || !first)
    toggle_popup(0, 0, FALSE);
  return 0;
}

static gboolean instance_running(void) {
  GDBusConnection *c = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  if (!c)
    return FALSE;
  gboolean owned = FALSE;
  GVariant *r = g_dbus_connection_call_sync(
      c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", APP_ID),
      G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
  if (r) {
    g_variant_get(r, "(b)", &owned);
    g_variant_unref(r);
  }
  g_object_unref(c);
  return owned;
}

/* --version always runs here; --list and --quit run here only when no
 * instance is running, so they never leave a tray daemon behind. */
static gint on_local_options(GApplication *a, GVariantDict *o, gpointer d) {
  (void)a;
  (void)d;
  if (g_variant_dict_contains(o, "version")) {
    g_print("%s %s\n", APP_NAME, APP_VERSION);
    return 0;
  }
  gboolean list = g_variant_dict_contains(o, "list");
  gboolean quit = g_variant_dict_contains(o, "quit");
  if ((!list && !quit) || instance_running())
    return -1; /* continue: start, or forward to the running instance */
  if (quit)
    return 0;
  GPtrArray *tmp = new_items();
  char *why = NULL;
  int rc = 0;
  if (store_read(tmp, &why) == READ_BAD) {
    g_printerr("%s: %s: %s\n", APP_NAME, store_path, why);
    rc = 1;
  } else {
    print_items(tmp, NULL);
  }
  g_free(why);
  g_ptr_array_unref(tmp);
  return rc;
}

int main(int argc, char **argv) {
  /* No core dumps and no same-user ptrace: memory may hold secrets. */
  prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
  signal(SIGPIPE, SIG_IGN); /* a paste target may close its pipe early */
  gdk_set_allowed_backends("wayland,x11");
  store_path = g_build_filename(g_get_home_dir(), STORE_NAME, NULL);
  items = new_items();

  app = gtk_application_new(APP_ID, G_APPLICATION_HANDLES_COMMAND_LINE);
  const GOptionEntry opts[] = {
      {"toggle", 't', 0, G_OPTION_ARG_NONE, NULL, "Toggle the popup", NULL},
      {"list", 'l', 0, G_OPTION_ARG_NONE, NULL,
       "List registers (never prints secret contents)", NULL},
      {"quit", 'q', 0, G_OPTION_ARG_NONE, NULL, "Quit velloreg", NULL},
      {"version", 'v', 0, G_OPTION_ARG_NONE, NULL, "Print the version", NULL},
#ifdef VELLOREG_TEST
      {"test-activate", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_INT, NULL,
       "Test hook: copy register N (1-based)", "N"},
      {"test-step", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_STRING, NULL,
       "Test hook, see test_step()", "STEP"},
#endif
      {NULL, 0, 0, 0, NULL, NULL, NULL},
  };
  g_application_add_main_option_entries(G_APPLICATION(app), opts);
  g_signal_connect(app, "handle-local-options", G_CALLBACK(on_local_options),
                   NULL);
  g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
  g_signal_connect(app, "command-line", G_CALLBACK(on_cmdline), NULL);
  int rc = g_application_run(G_APPLICATION(app), argc, argv);
  g_object_unref(app);
  return rc;
}
