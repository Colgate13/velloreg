/*
 * velloreg - pinned clipboard registers for Linux desktops.
 *
 * A tiny companion to your clipboard history: the things you always need at
 * hand (emails, commands, addresses, passwords, screenshots, files) live in
 * "registers" r0, r1, r2... one click or one shortcut away.
 *
 * Single file, one program for every desktop; it uses what the desktop has.
 * On KDE Plasma: a popup through layer-shell with KWin blur, the clipboard
 * via wlr data-control (the protocol Klipper itself uses) and shortcuts via
 * kglobalaccel. Elsewhere (GNOME): a plain window, GTK's clipboard (read
 * while the popup has the focus) and shortcuts via the GlobalShortcuts
 * portal. Tray icon via StatusNotifierItem (D-Bus) wherever a tray exists,
 * and two JSON files:
 *   ~/.velloreg                     registers (mode 0600, path configurable)
 *   ~/.config/velloreg/config.json  settings (also edited by the gear button)
 *
 * Build:   make            (see Makefile; plain command below)
 *   clang -std=c17 -O2 -Wall -Wextra -Wpedantic -o velloreg main.c -lm \
 *     $(pkg-config --cflags --libs gtk+-3.0 gtk-layer-shell-0 \
 *       json-glib-1.0 wayland-client)
 *
 * Usage:
 *   velloreg              start in the tray (if already running: toggle popup)
 *   velloreg --toggle     toggle the popup next to the tray
 *   velloreg --pointer    toggle the popup at the mouse pointer
 *   velloreg --pin        pin what is on the clipboard now
 *   velloreg --settings   open the settings window
 *   velloreg --list       list registers (never prints secret contents)
 *   velloreg --quit       quit the running instance
 *   velloreg --version    print the version
 *
 * Registers file format:
 *   [ { "label": "Name", "text": "content", "secret": false },
 *     { "label": "Logo", "kind": "image", "png": "<base64>" },
 *     { "label": "Docs", "kind": "files", "uris": [ "file:///..." ] } ]
 * Secret registers show as dots, are copied with
 * x-kde-passwordManagerHint=secret (Klipper keeps them out of its history)
 * and are cleared from the clipboard after 30 seconds (configurable).
 *
 * The registers file is never overwritten when it cannot be read or parsed,
 * and changes made outside the app are reloaded before the app writes.
 *
 * SPDX-License-Identifier: MIT (see LICENSE)
 */
#define _DEFAULT_SOURCE /* explicit_bzero, st_mtim */
#define _GNU_SOURCE     /* pipe2 */
#include <gdk/gdkwayland.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-prototypes" /* library header */
#include <gtk-layer-shell.h>
#pragma GCC diagnostic pop
#include <errno.h>
#include <fcntl.h>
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
#define APP_PATH "/com/velloware/velloreg"
#define APP_NAME "velloreg"
#define APP_VERSION "1.1.0"
#define STORE_NAME ".velloreg"
#define RELOAD_DEBOUNCE_MS 300
#define FLASH_SECS 4
#define READ_TIMEOUT_MS 3000   /* longest wait for clipboard data */
#define POINTER_TIMEOUT_MS 800 /* longest wait for KWin's pointer position */
#define POINTER_PLUGIN "velloreg-pointer"
#define THUMB_W 56
#define THUMB_H 40
/* Largest image decoded for a preview: a tiny PNG or JPEG can claim
 * 50000x50000 pixels and take gigabytes once decoded, so the size in its
 * header is checked first. 40 MP is more than a screenshot of three 4K
 * monitors. */
#define MAX_PIXELS (40 * 1000 * 1000)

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

static void wipe_free(char *s) {
  if (!s)
    return;
  explicit_bzero(s, strlen(s));
  g_free(s);
}

/* ---- Settings: ~/.config/velloreg/config.json ---- */
typedef struct {
  char *store;     /* registers file, may start with ~/ */
  char *tray_icon; /* icon theme name, or an image file path */
  char *accent;    /* #rrggbb */
  gboolean hide_after_copy, confirm_delete, show_clipboard, notify_pin, blur;
  int secret_secs, max_item_mib, opacity, radius, width, height, gap;
} Config;

static Config cfg;

typedef struct {
  const char *key;
  int *val;
  int def, min, max;
} IntOpt;
typedef struct {
  const char *key;
  gboolean *val;
  gboolean def;
} BoolOpt;
typedef struct {
  const char *key;
  char **val;
  const char *def;
} StrOpt;

static const StrOpt str_opts[] = {
    {"store", &cfg.store, "~/" STORE_NAME},
    {"tray_icon", &cfg.tray_icon, "velloreg-tray"},
    {"accent", &cfg.accent, "#bd93f9"},
};
static const BoolOpt bool_opts[] = {
    {"close_after_copy", &cfg.hide_after_copy, TRUE},
    {"confirm_delete", &cfg.confirm_delete, TRUE},
    {"show_clipboard", &cfg.show_clipboard, TRUE},
    {"notify_on_pin", &cfg.notify_pin, TRUE},
    {"blur", &cfg.blur, TRUE},
};
static const IntOpt int_opts[] = {
    {"secret_seconds", &cfg.secret_secs, 30, 5, 3600},
    {"max_item_mib", &cfg.max_item_mib, 8, 1, 64},
    {"opacity", &cfg.opacity, 62, 20, 100},
    {"radius", &cfg.radius, 12, 0, 24},
    {"width", &cfg.width, 400, 320, 900},
    {"height", &cfg.height, 460, 300, 1000},
    {"gap", &cfg.gap, 4, 0, 200},
};

static char *cfg_path;           /* ~/.config/velloreg/config.json */
static char *cfg_problem;        /* why the file (or part of it) was not used */
static char *cfg_last;           /* what we last read or wrote */
static gboolean cfg_store_given; /* the file names a valid "store" */

static void config_defaults(void) {
  for (size_t i = 0; i < G_N_ELEMENTS(str_opts); i++) {
    g_free(*str_opts[i].val);
    *str_opts[i].val = g_strdup(str_opts[i].def);
  }
  for (size_t i = 0; i < G_N_ELEMENTS(bool_opts); i++)
    *bool_opts[i].val = bool_opts[i].def;
  for (size_t i = 0; i < G_N_ELEMENTS(int_opts); i++)
    *int_opts[i].val = int_opts[i].def;
}

static gboolean valid_accent(const char *s) {
  if (!s || strlen(s) != 7 || s[0] != '#')
    return FALSE;
  for (int i = 1; i < 7; i++)
    if (!g_ascii_isxdigit(s[i]))
      return FALSE;
  return TRUE;
}

static gboolean holds(JsonNode *n, GType t) {
  return n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == t;
}

/* A bad value falls back to its default; the rest of the file still counts. */
static void config_parse(const char *data, gsize len) {
  config_defaults();
  cfg_store_given = FALSE;
  g_clear_pointer(&cfg_problem, g_free);
  JsonParser *p = json_parser_new();
  GError *err = NULL;
  JsonNode *root = NULL;
  if (!json_parser_load_from_data(p, data, (gssize)len, &err)) {
    cfg_problem = g_strdup_printf("is not valid JSON (%s)", err->message);
    g_error_free(err);
  } else if (!(root = json_parser_get_root(p)) ||
             !JSON_NODE_HOLDS_OBJECT(root)) {
    cfg_problem = g_strdup("must be a JSON object: { ... }");
  } else {
    JsonObject *o = json_node_get_object(root);
    GString *bad = g_string_new(NULL);
    for (size_t i = 0; i < G_N_ELEMENTS(str_opts); i++) {
      JsonNode *n = json_object_get_member(o, str_opts[i].key);
      if (!n)
        continue;
      const char *v = holds(n, G_TYPE_STRING) ? json_node_get_string(n) : NULL;
      gboolean ok = v && v[0] && strlen(v) < 4096 &&
                    (str_opts[i].val != &cfg.accent || valid_accent(v));
      if (ok) {
        g_free(*str_opts[i].val);
        *str_opts[i].val = g_strdup(v);
        cfg_store_given |= str_opts[i].val == &cfg.store;
      } else {
        g_string_append_printf(bad, "%s%s", bad->len ? ", " : "",
                               str_opts[i].key);
      }
    }
    for (size_t i = 0; i < G_N_ELEMENTS(bool_opts); i++) {
      JsonNode *n = json_object_get_member(o, bool_opts[i].key);
      if (!n)
        continue;
      if (holds(n, G_TYPE_BOOLEAN))
        *bool_opts[i].val = json_node_get_boolean(n);
      else
        g_string_append_printf(bad, "%s%s", bad->len ? ", " : "",
                               bool_opts[i].key);
    }
    for (size_t i = 0; i < G_N_ELEMENTS(int_opts); i++) {
      JsonNode *n = json_object_get_member(o, int_opts[i].key);
      if (!n)
        continue;
      gint64 v = holds(n, G_TYPE_INT64) ? json_node_get_int(n) : G_MININT64;
      if (v >= int_opts[i].min && v <= int_opts[i].max)
        *int_opts[i].val = (int)v;
      else
        g_string_append_printf(bad, "%s%s", bad->len ? ", " : "",
                               int_opts[i].key);
    }
    if (bad->len)
      cfg_problem = g_strdup_printf("has invalid values (%s); their defaults "
                                    "are used",
                                    bad->str);
    g_string_free(bad, TRUE);
  }
  g_object_unref(p);
  if (cfg_problem)
    g_warning("velloreg: %s %s", cfg_path, cfg_problem);
}

/* TRUE when the file exists (whether or not it was usable). */
static gboolean config_load(void) {
  gchar *data = NULL;
  gsize len = 0;
  GError *err = NULL;
  if (!g_file_get_contents(cfg_path, &data, &len, &err)) {
    gboolean missing = g_error_matches(err, G_FILE_ERROR, G_FILE_ERROR_NOENT);
    config_defaults();
    g_clear_pointer(&cfg_problem, g_free);
    if (!missing) {
      cfg_problem = g_strdup_printf("could not be read (%s)", err->message);
      g_warning("velloreg: %s %s", cfg_path, cfg_problem);
    }
    g_error_free(err);
    g_clear_pointer(&cfg_last, g_free);
    return !missing;
  }
  config_parse(data, len);
  g_free(cfg_last);
  cfg_last = data;
  return TRUE;
}

static gboolean config_save(void) {
  JsonBuilder *b = json_builder_new();
  json_builder_begin_object(b);
  for (size_t i = 0; i < G_N_ELEMENTS(str_opts); i++) {
    json_builder_set_member_name(b, str_opts[i].key);
    json_builder_add_string_value(b, *str_opts[i].val);
  }
  for (size_t i = 0; i < G_N_ELEMENTS(bool_opts); i++) {
    json_builder_set_member_name(b, bool_opts[i].key);
    json_builder_add_boolean_value(b, *bool_opts[i].val);
  }
  for (size_t i = 0; i < G_N_ELEMENTS(int_opts); i++) {
    json_builder_set_member_name(b, int_opts[i].key);
    json_builder_add_int_value(b, *int_opts[i].val);
  }
  json_builder_end_object(b);
  JsonGenerator *g = json_generator_new();
  JsonNode *root = json_builder_get_root(b);
  json_generator_set_root(g, root);
  json_generator_set_pretty(g, TRUE);
  gchar *data = json_generator_to_data(g, NULL);
  json_node_unref(root);
  g_object_unref(g);
  g_object_unref(b);

  char *dir = g_path_get_dirname(cfg_path);
  g_mkdir_with_parents(dir, 0700);
  g_free(dir);
  /* A file we could not use is kept aside, never silently replaced. */
  if (cfg_problem && g_file_test(cfg_path, G_FILE_TEST_EXISTS)) {
    char *bak = g_strconcat(cfg_path, ".broken", NULL);
    g_rename(cfg_path, bak);
    g_free(bak);
  }
  GError *err = NULL;
  gboolean ok = g_file_set_contents_full(
      cfg_path, data, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &err);
  if (ok) {
    g_free(cfg_last);
    cfg_last = data;
    g_clear_pointer(&cfg_problem, g_free);
  } else {
    g_warning("velloreg: could not save %s: %s", cfg_path, err->message);
    g_error_free(err);
    g_free(data);
  }
  return ok;
}

/* "~/x" or "/x" -> absolute, normalized path; anything else -> NULL. */
static char *expand_path(const char *p) {
  if (!p)
    return NULL;
  char *s = g_strstrip(g_strdup(p));
  char *out = NULL;
  if (g_str_equal(s, "~"))
    out = g_strdup(g_get_home_dir());
  else if (g_str_has_prefix(s, "~/"))
    out = g_build_filename(g_get_home_dir(), s + 2, NULL);
  else if (g_path_is_absolute(s))
    out = g_strdup(s);
  g_free(s);
  if (out) {
    char *c = g_canonicalize_filename(out, NULL);
    g_free(out);
    out = c;
  }
  return out;
}

/* /home/me/x -> ~/x, for display. */
static char *tilde(const char *path) {
  const char *home = g_get_home_dir();
  size_t n = strlen(home);
  if (strncmp(path, home, n) == 0 && path[n] == '/')
    return g_strconcat("~", path + n, NULL);
  return g_strdup(path);
}

/* ---- Data model ---- */
typedef enum { KIND_TEXT, KIND_IMAGE, KIND_FILES } Kind;

typedef struct {
  char *label;
  char *text;  /* text: the content; files: file:// URIs, one per line */
  GBytes *png; /* image: PNG data */
  int w, h;    /* image size */
  gboolean secret;
  Kind kind;
  GdkPixbuf *thumb; /* cached list thumbnail */
  int thumb_scale;
} Item;

typedef enum { READ_OK, READ_MISSING, READ_EMPTY, READ_BAD } ReadResult;

static GPtrArray *items;      /* Item* */
static char *store_path;      /* absolute path of the registers file */
static char *store_shown;     /* the same with ~/ for messages */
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

static void item_free(gpointer p) {
  Item *it = p;
  g_free(it->label);
  wipe_free(it->text);
  if (it->png)
    g_bytes_unref(it->png);
  if (it->thumb)
    g_object_unref(it->thumb);
  g_free(it);
}

static GPtrArray *new_items(void) {
  return g_ptr_array_new_with_free_func(item_free);
}

static void set_store_path(char *path) {
  g_free(store_path);
  store_path = path;
  g_free(store_shown);
  store_shown = tilde(path);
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
  if (!holds(n, G_TYPE_STRING)) {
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
  if (!holds(n, G_TYPE_BOOLEAN)) {
    *bad = TRUE;
    return TRUE;
  }
  return json_node_get_boolean(n);
}

static gboolean png_size(GBytes *b, int *w, int *h) {
  static const guint8 sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
  gsize n = 0;
  const guint8 *d = b ? g_bytes_get_data(b, &n) : NULL;
  if (!d || n < 24 || memcmp(d, sig, 8) != 0 || memcmp(d + 12, "IHDR", 4) != 0)
    return FALSE;
  guint32 W =
      (guint32)d[16] << 24 | (guint32)d[17] << 16 | (guint32)d[18] << 8 | d[19];
  guint32 H =
      (guint32)d[20] << 24 | (guint32)d[21] << 16 | (guint32)d[22] << 8 | d[23];
  if (!W || !H || W > 100000 || H > 100000)
    return FALSE;
  *w = (int)W;
  *h = (int)H;
  return TRUE;
}

/* Width and height from a JPEG's frame header, without decoding it. */
static gboolean jpeg_size(const guint8 *d, gsize n, int *w, int *h) {
  if (n < 4 || d[0] != 0xFF || d[1] != 0xD8)
    return FALSE;
  gsize i = 2;
  while (i + 4 <= n) {
    if (d[i] != 0xFF)
      return FALSE;
    guint8 m = d[i + 1];
    if (m == 0xFF) { /* fill byte */
      i++;
      continue;
    }
    if (m == 0xD9 || m == 0xDA) /* end of image or start of scan: no frame */
      return FALSE;
    gsize len = (gsize)d[i + 2] << 8 | d[i + 3];
    if (len < 2)
      return FALSE;
    gboolean sof =
        m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
    if (sof) {
      if (i + 9 > n || len < 7)
        return FALSE;
      *h = d[i + 5] << 8 | d[i + 6];
      *w = d[i + 7] << 8 | d[i + 8];
      return *w > 0 && *h > 0;
    }
    i += 2 + len;
  }
  return FALSE;
}

static gboolean pixels_ok(int w, int h) {
  return w > 0 && h > 0 && (gint64)w * h <= MAX_PIXELS;
}

static gboolean valid_file_uri(const char *u) {
  if (!g_str_has_prefix(u, "file:///") || strpbrk(u, "\r\n"))
    return FALSE;
  char *p = g_filename_from_uri(u, NULL, NULL);
  gboolean ok = p != NULL;
  g_free(p);
  return ok;
}

/* Fills *it; returns NULL when the item is fine, or what is wrong with it. */
static const char *parse_item(JsonObject *o, Item *it) {
  gboolean bad = FALSE;
  it->label = g_strdup(member_string(o, "label", &bad));
  it->secret = member_secret(o, &bad);
  const char *kind = member_string(o, "kind", &bad);
  if (bad)
    return "has a field of the wrong type (label, text and kind are strings, "
           "secret is true/false)";

  if (!kind[0] || g_str_equal(kind, "text")) {
    it->kind = KIND_TEXT;
    it->text = g_strdup(member_string(o, "text", &bad));
    return bad ? "has a \"text\" that is not a string" : NULL;
  }
  it->text = g_strdup("");
  if (g_str_equal(kind, "image")) {
    it->kind = KIND_IMAGE;
    const char *b64 = member_string(o, "png", &bad);
    gsize n = 0;
    guchar *raw = !bad && b64[0] ? g_base64_decode(b64, &n) : NULL;
    if (!raw || !n) {
      g_free(raw);
      return "is an image without \"png\" data";
    }
    it->png = g_bytes_new_take(raw, n);
    return png_size(it->png, &it->w, &it->h)
               ? NULL
               : "has \"png\" data that is not a PNG image";
  }
  if (g_str_equal(kind, "files")) {
    it->kind = KIND_FILES;
    JsonNode *n = json_object_get_member(o, "uris");
    if (!n || !JSON_NODE_HOLDS_ARRAY(n))
      return "is a files register without a \"uris\" list";
    JsonArray *a = json_node_get_array(n);
    guint len = json_array_get_length(a);
    if (!len)
      return "has an empty \"uris\" list";
    GString *s = g_string_new(NULL);
    for (guint i = 0; i < len; i++) {
      JsonNode *e = json_array_get_element(a, i);
      const char *u = holds(e, G_TYPE_STRING) ? json_node_get_string(e) : NULL;
      if (!u || !valid_file_uri(u)) {
        g_string_free(s, TRUE);
        return "has a \"uris\" entry that is not a file:// URI";
      }
      if (s->len)
        g_string_append_c(s, '\n');
      g_string_append(s, u);
    }
    g_free(it->text);
    it->text = g_string_free(s, FALSE);
    return NULL;
  }
  return "has an unknown \"kind\" (use text, image or files)";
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
        Item *it = g_new0(Item, 1);
        const char *problem = parse_item(json_node_get_object(n), it);
        g_ptr_array_add(out, it);
        if (problem) {
          *why = g_strdup_printf("item %u %s", k, problem);
          r = READ_BAD;
        }
      }
    }
  }
  g_object_unref(p);
  return r;
}

static ReadResult store_read_at(const char *path, GPtrArray *out, char **why) {
  gchar *data = NULL;
  gsize len = 0;
  GError *err = NULL;
  if (!g_file_get_contents(path, &data, &len, &err)) {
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

static ReadResult store_read(GPtrArray *out, char **why) {
  return store_read_at(store_path, out, why);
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
    if (it->kind == KIND_IMAGE) {
      gsize n = 0;
      const guchar *d = g_bytes_get_data(it->png, &n);
      char *b64 = g_base64_encode(d, n);
      json_builder_set_member_name(b, "kind");
      json_builder_add_string_value(b, "image");
      json_builder_set_member_name(b, "png");
      json_builder_add_string_value(b, b64);
      g_free(b64);
    } else if (it->kind == KIND_FILES) {
      json_builder_set_member_name(b, "kind");
      json_builder_add_string_value(b, "files");
      json_builder_set_member_name(b, "uris");
      json_builder_begin_array(b);
      char **v = g_strsplit(it->text, "\n", -1);
      for (char **u = v; *u; u++)
        if (**u)
          json_builder_add_string_value(b, *u);
      g_strfreev(v);
      json_builder_end_array(b);
    } else {
      json_builder_set_member_name(b, "text");
      json_builder_add_string_value(b, it->text);
    }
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

/* "file:///a\nfile:///b" as text/uri-list, GNOME's copied-files list, or
 * plain paths (for text targets). */
typedef enum { URIS_LIST, URIS_GNOME, URIS_PATHS } UriForm;

static char *uris_as(const char *uris, UriForm f) {
  char **v = g_strsplit(uris, "\n", -1);
  GString *s = g_string_new(f == URIS_GNOME ? "copy" : NULL);
  for (char **u = v; *u; u++) {
    if (!**u)
      continue;
    if (f == URIS_LIST) {
      g_string_append(s, *u);
      g_string_append(s, "\r\n");
    } else if (f == URIS_GNOME) {
      g_string_append_c(s, '\n');
      g_string_append(s, *u);
    } else {
      char *path = g_filename_from_uri(*u, NULL, NULL);
      if (s->len)
        g_string_append_c(s, '\n');
      g_string_append(s, path ? path : *u);
      g_free(path);
    }
  }
  g_strfreev(v);
  return g_string_free(s, FALSE);
}

static guint count_lines(const char *s) {
  guint n = s[0] ? 1 : 0;
  for (; *s; s++)
    if (*s == '\n')
      n++;
  return n;
}

static gboolean same_content(const Item *it, Kind kind, const char *text,
                             GBytes *png) {
  if (it->kind != kind)
    return FALSE;
  if (kind == KIND_IMAGE)
    return it->png && png && g_bytes_equal(it->png, png);
  return text && g_strcmp0(it->text, text) == 0;
}

/* ---- UI state ---- */
typedef enum { PLACE_TRAY, PLACE_POINTER, PLACE_CENTER } Place;

static GtkApplication *app;
static GDBusConnection *bus;
static GtkWidget *win, *frame, *stack, *search, *listbox, *placeholder,
    *status_lbl, *brand_lbl;
static GtkWidget *clipbar, *clip_icon, *clip_prev, *clip_hint;
static GtkWidget *ed_title, *ed_name, *ed_text, *ed_pass, *ed_secret,
    *ed_content, *ed_error, *ed_media_img, *ed_media_lbl;
static int editing = -1; /* -1 = new register */
static Kind edit_kind;
static char *edit_orig_label;
static gboolean edit_orig_secret;
static char *edit_media_text; /* image/files content kept for "save as new" */
static GBytes *edit_media_png;
static gint64 last_hide;
static int last_x = -1, last_y = -1;
/* What the desktop offers, found at startup. KDE Plasma has it all; other
 * desktops (GNOME) get a plain window, GTK's clipboard and portal shortcuts. */
static gboolean has_kwin;      /* KWin answers on D-Bus */
static char *activation_token; /* lets the next popup take the focus */
static gboolean reload_pending;
static guint reload_timer, flash_timer, blur_retry, armed_timer;
static int armed_delete = -1;
static GFileMonitor *store_mon;

static void rebuild_list(void);
static void hide_popup(void);
static void clipbar_refresh(void);
static void settings_sync(void);
static void notify(const char *body);

static gboolean editor_open(void) {
  return g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(stack)),
                   "edit") == 0;
}

static gboolean popup_visible(void) {
  return win && gtk_widget_get_visible(win);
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

/* In the popup when it is open, as a notification otherwise. */
static void report(const char *msg) {
  if (popup_visible())
    flash(msg);
  else if (cfg.notify_pin)
    notify(msg);
  g_message("velloreg: %s", msg);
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

static void store_watch(void) {
  if (store_mon) {
    g_file_monitor_cancel(store_mon);
    g_object_unref(store_mon);
  }
  GFile *f = g_file_new_for_path(store_path);
  store_mon = g_file_monitor_file(f, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
  if (store_mon)
    g_signal_connect(store_mon, "changed", G_CALLBACK(on_store_changed), NULL);
  g_object_unref(f);
}

/* Call before any change: never write over edits made outside the app. */
static gboolean store_ready_for_change(void) {
  if (store_broken) {
    char *m = g_strdup_printf("%s has a problem: nothing saved", store_shown);
    flash(m);
    g_free(m);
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

/* Point velloreg at another registers file. An existing file is used as it
 * is; a missing one receives the current registers (moved, not copied). */
static gboolean switch_store(const char *typed, char **msg) {
  char *np = expand_path(typed);
  if (!np) {
    *msg = g_strdup("use an absolute path, or one that starts with ~/");
    return FALSE;
  }
  if (g_str_equal(np, store_path)) {
    g_free(np);
    *msg = g_strdup("already using this file");
    return TRUE;
  }
  char *dir = g_path_get_dirname(np);
  gboolean dir_ok = g_file_test(dir, G_FILE_TEST_IS_DIR);
  g_free(dir);
  if (!dir_ok) {
    g_free(np);
    *msg = g_strdup("that folder does not exist");
    return FALSE;
  }

  struct stat sb;
  if (lstat(np, &sb) == 0) {
    if (!S_ISREG(sb.st_mode)) {
      g_free(np);
      *msg = g_strdup("that is not a regular file (symlinks are not followed)");
      return FALSE;
    }
    GPtrArray *fresh = new_items();
    char *why = NULL;
    if (store_read_at(np, fresh, &why) == READ_BAD) {
      *msg = g_strdup_printf("that file %s; nothing changed", why);
      g_free(why);
      g_ptr_array_unref(fresh);
      g_free(np);
      return FALSE;
    }
    set_store_path(np);
    replace_items(fresh);
    clear_broken();
    reload_pending = FALSE;
    *msg =
        g_strdup_printf("now using %s (%u registers)", store_shown, items->len);
  } else if (errno == ENOENT) {
    if (store_broken) {
      g_free(np);
      *msg = g_strdup("the current file has a problem: fix it first, or pick "
                      "a file that exists");
      return FALSE;
    }
    if (reload_pending || disk_changed())
      store_reload();
    char *old = g_strdup(store_path);
    struct stat ob;
    gboolean had = lstat(old, &ob) == 0 && S_ISREG(ob.st_mode);
    set_store_path(np);
    gboolean ok = had && rename(old, store_path) == 0;
    if (!ok) { /* other filesystem, or no old file: write, then remove */
      ok = store_save();
      if (ok && had)
        g_unlink(old);
    }
    if (!ok) {
      set_store_path(old);
      *msg = g_strdup("could not write there; nothing changed");
      return FALSE;
    }
    g_free(old);
    *msg = g_strdup_printf("moved %u registers to %s", items->len, store_shown);
  } else {
    *msg = g_strdup_printf("cannot use that path (%s)", g_strerror(errno));
    g_free(np);
    return FALSE;
  }
  fix_permissions();
  remember_disk_state();
  store_watch();
  g_free(cfg.store);
  cfg.store = g_strdup(store_shown);
  config_save();
  rebuild_list();
  return TRUE;
}

/* ---- Clipboard: what we serve ---- */
static struct {
  Kind kind;
  char *text; /* text, or URIs one per line */
  GBytes *png;
  gboolean secret;
} clip;
static guint clip_timer;
static gboolean gtk_owned; /* our copy is served through GTK */

static gboolean clip_live(void) { return clip.text || clip.png; }

static void clip_drop(void) {
  wipe_free(clip.text);
  clip.text = NULL;
  g_clear_pointer(&clip.png, g_bytes_unref);
  clip.secret = FALSE;
  clip.kind = KIND_TEXT;
}

/* The bytes we serve for one MIME type. Free with wipe_buf(). */
static char *clip_payload(const char *mime, size_t *len) {
  char *buf;
  if (strcmp(mime, "x-kde-passwordManagerHint") == 0) {
    buf = g_strdup("secret");
  } else if (clip.kind == KIND_IMAGE) {
    gsize n = 0;
    const void *p = clip.png ? g_bytes_get_data(clip.png, &n) : NULL;
    buf = g_malloc(n ? n : 1);
    if (n)
      memcpy(buf, p, n);
    *len = n;
    return buf;
  } else if (clip.kind == KIND_FILES) {
    UriForm f = strcmp(mime, "text/uri-list") == 0 ? URIS_LIST
                : strcmp(mime, "x-special/gnome-copied-files") == 0
                    ? URIS_GNOME
                    : URIS_PATHS;
    buf = uris_as(clip.text, f);
  } else {
    buf = g_strdup(clip.text);
  }
  *len = strlen(buf);
  return buf;
}

static void wipe_buf(char *buf, size_t len) {
  explicit_bzero(buf, len);
  g_free(buf);
}

/* GTK target infos */
enum { TGT_TEXT, TGT_HINT, TGT_RAW };

static void clip_get(GtkClipboard *cb, GtkSelectionData *sd, guint info,
                     gpointer d) {
  (void)cb;
  (void)d;
  if (!clip_live())
    return;
  GdkAtom target = gtk_selection_data_get_target(sd);
  char *mime = gdk_atom_name(target);
  size_t len = 0;
  if (info == TGT_TEXT) { /* GTK converts to whichever text type was asked */
    char *t = clip_payload("text/plain", &len);
    gtk_selection_data_set_text(sd, t, (gint)len);
    wipe_buf(t, len);
  } else {
    char *buf = clip_payload(
        info == TGT_HINT ? "x-kde-passwordManagerHint" : mime, &len);
    gtk_selection_data_set(sd, target, 8, (const guchar *)buf, (gint)len);
    wipe_buf(buf, len);
  }
  g_free(mime);
}

static void clip_clear(GtkClipboard *cb, gpointer d) {
  (void)cb;
  (void)d;
  gtk_owned = FALSE;
  clip_drop();
}

/* data-control listener tables */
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

/* An offer from another client: its MIME types, read only when asked. */
typedef struct {
  struct wl_proxy *proxy;
  GPtrArray *mimes;
} Offer;

static Offer *sel_offer; /* what is on the clipboard now */
static guint sel_serial; /* bumps whenever the clipboard changes */
static guint clip_idle;

static void offer_free(Offer *of) {
  if (!of)
    return;
  if (of->proxy) /* NULL: a list of types GTK gave us */
    wl_proxy_marshal_flags(of->proxy, 1, NULL, wl_proxy_get_version(of->proxy),
                           WL_MARSHAL_FLAG_DESTROY);
  g_ptr_array_unref(of->mimes);
  g_free(of);
}

static void dc_offer_mime(void *d, struct wl_proxy *o, const char *mime) {
  (void)o;
  Offer *of = d;
  if (of->mimes->len < 128)
    g_ptr_array_add(of->mimes, g_strdup(mime));
}
static const DcOfferListener dc_offer_listener = {dc_offer_mime};

static void dc_data_offer(void *d, struct wl_proxy *dev, struct wl_proxy *o) {
  (void)d;
  (void)dev;
  Offer *of = g_new0(Offer, 1);
  of->proxy = o;
  of->mimes = g_ptr_array_new_with_free_func(g_free);
  wl_proxy_add_listener(o, (void (**)(void))&dc_offer_listener, of);
}

static gboolean clip_changed_idle(gpointer d) {
  (void)d;
  clip_idle = 0;
  if (popup_visible())
    clipbar_refresh();
  return G_SOURCE_REMOVE;
}

static void dc_selection(void *d, struct wl_proxy *dev, struct wl_proxy *o) {
  (void)d;
  (void)dev;
  offer_free(sel_offer);
  sel_offer = o ? wl_proxy_get_user_data(o) : NULL;
  sel_serial++;
  if (!clip_idle)
    clip_idle = g_idle_add(clip_changed_idle, NULL);
}

static void dc_primary(void *d, struct wl_proxy *dev, struct wl_proxy *o) {
  (void)d;
  (void)dev;
  if (o)
    offer_free(wl_proxy_get_user_data(o));
}

static void dc_finished(void *d, struct wl_proxy *dev) {
  (void)d;
  offer_free(sel_offer);
  sel_offer = NULL;
  wl_proxy_marshal_flags(dev, 1, NULL, wl_proxy_get_version(dev),
                         WL_MARSHAL_FLAG_DESTROY);
  dc_device = NULL;
}
static const DcDeviceListener dc_device_listener = {dc_data_offer, dc_selection,
                                                    dc_finished, dc_primary};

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
  if (src != dc_source || !clip_live()) {
    close(fd);
    return;
  }
  size_t len = 0;
  char *buf = clip_payload(mime, &len);
  SendJob *j = g_new0(SendJob, 1);
  j->fd = fd;
  j->len = len;
  j->buf = buf;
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
    clip_drop();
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

static const char *const text_mimes[] = {
    "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT"};
static const char *const file_mimes[] = {
    "text/uri-list", "x-special/gnome-copied-files", "text/plain;charset=utf-8",
    "text/plain", "UTF8_STRING"};
static const char *const image_mimes[] = {"image/png"};

static gboolean dc_copy(const Item *it) {
  if (!dc_mgr || !dc_device)
    return FALSE;
  const char *const *mimes = text_mimes;
  size_t n = G_N_ELEMENTS(text_mimes);
  if (it->kind == KIND_FILES) {
    mimes = file_mimes;
    n = G_N_ELEMENTS(file_mimes);
  } else if (it->kind == KIND_IMAGE) {
    mimes = image_mimes;
    n = G_N_ELEMENTS(image_mimes);
  }
  struct wl_proxy *src =
      wl_proxy_marshal_flags(dc_mgr, 0, &zwlr_data_control_source_v1_interface,
                             wl_proxy_get_version(dc_mgr), 0, NULL);
  wl_proxy_add_listener(src, (void (**)(void))&dc_source_listener, NULL);
  for (size_t i = 0; i < n; i++)
    wl_proxy_marshal_flags(src, 0, NULL, 1, 0, mimes[i]);
  if (it->secret)
    wl_proxy_marshal_flags(src, 0, NULL, 1, 0, "x-kde-passwordManagerHint");

  /* The previous source gets "cancelled" later; it is no longer dc_source by
   * then, so it is only destroyed. Wipe its data now. */
  clip_drop();
  clip.kind = it->kind;
  clip.text = it->kind == KIND_IMAGE ? NULL : g_strdup(it->text);
  clip.png = it->png ? g_bytes_ref(it->png) : NULL;
  clip.secret = it->secret;
  dc_source = src;
  wl_proxy_marshal_flags(dc_device, 0, NULL, wl_proxy_get_version(dc_device), 0,
                         src);
  wl_flush();
  return TRUE;
}

/* Without data-control (GNOME and others) GTK serves the copy. Wayland only
 * accepts it right after an input event on our window: the click or key
 * that chose the register. */
static gboolean gtk_copy(const Item *it) {
  GtkTargetList *tl = gtk_target_list_new(NULL, 0);
  if (it->kind == KIND_IMAGE) {
    gtk_target_list_add(tl, gdk_atom_intern_static_string("image/png"), 0,
                        TGT_RAW);
  } else {
    if (it->kind == KIND_FILES) {
      gtk_target_list_add(tl, gdk_atom_intern_static_string("text/uri-list"), 0,
                          TGT_RAW);
      gtk_target_list_add(
          tl, gdk_atom_intern_static_string("x-special/gnome-copied-files"), 0,
          TGT_RAW);
    }
    gtk_target_list_add_text_targets(tl, TGT_TEXT);
  }
  if (it->secret)
    gtk_target_list_add(
        tl, gdk_atom_intern_static_string("x-kde-passwordManagerHint"), 0,
        TGT_HINT);
  int n = 0;
  GtkTargetEntry *t = gtk_target_table_new_from_list(tl, &n);

  clip_drop();
  gboolean ok =
      gtk_clipboard_set_with_data(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), t,
                                  (guint)n, clip_get, clip_clear, NULL);
  if (ok) { /* after set: setting clears (and drops) the previous copy */
    clip.kind = it->kind;
    clip.text = it->kind == KIND_IMAGE ? NULL : g_strdup(it->text);
    clip.png = it->png ? g_bytes_ref(it->png) : NULL;
    clip.secret = it->secret;
    gtk_owned = TRUE;
  }
  gtk_target_table_free(t, n);
  gtk_target_list_unref(tl);
  return ok;
}

static gboolean clip_expire(gpointer d) {
  (void)d;
  clip_timer = 0;
  if (!clip_live() || !clip.secret)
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
  clip_drop();
  return G_SOURCE_REMOVE;
}

static gboolean copy_item(guint idx) {
  if (idx >= items->len)
    return FALSE;
  Item *it = items->pdata[idx];
  gboolean ok = dc_copy(it) || (!dc_device && gtk_copy(it));
  if (clip_timer) {
    g_source_remove(clip_timer);
    clip_timer = 0;
  }
  if (ok && it->secret)
    clip_timer =
        g_timeout_add_seconds((guint)cfg.secret_secs, clip_expire, NULL);
  return ok;
}

/* ---- Clipboard: reading what is on it (only when asked) ---- */
typedef void (*ReadDone)(guint8 *data, gsize len, gpointer user);

typedef struct {
  int fd;
  guint watch, timer;
  GByteArray *buf;
  gsize max;
  ReadDone done;
  gpointer user;
} ReadJob;

static void read_end(ReadJob *j, gboolean ok) {
  if (j->watch)
    g_source_remove(j->watch);
  if (j->timer)
    g_source_remove(j->timer);
  close(j->fd);
  j->done(ok ? j->buf->data : NULL, ok ? j->buf->len : 0, j->user);
  if (j->buf->len)
    explicit_bzero(j->buf->data, j->buf->len);
  g_byte_array_unref(j->buf);
  g_free(j);
}

static gboolean read_more(gint fd, GIOCondition c, gpointer d) {
  (void)c;
  ReadJob *j = d;
  guint8 tmp[16384];
  gboolean ok = FALSE;
  for (;;) {
    ssize_t n = read(fd, tmp, sizeof tmp);
    if (n > 0) {
      if (j->buf->len + (gsize)n > j->max)
        break; /* too big */
      g_byte_array_append(j->buf, tmp, (guint)n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == EAGAIN) {
      explicit_bzero(tmp, sizeof tmp);
      return G_SOURCE_CONTINUE;
    }
    ok = n == 0;
    break;
  }
  explicit_bzero(tmp, sizeof tmp);
  j->watch = 0; /* removed by returning G_SOURCE_REMOVE */
  read_end(j, ok);
  return G_SOURCE_REMOVE;
}

static gboolean read_timeout(gpointer d) {
  ReadJob *j = d;
  j->timer = 0;
  read_end(j, FALSE);
  return G_SOURCE_REMOVE;
}

/* Without data-control GTK reads the clipboard, which Wayland allows only
 * while one of our windows has the keyboard focus. A late answer after the
 * timeout is dropped. */
typedef struct {
  int refs; /* the GTK callback and the timer */
  gboolean ended;
  guint timer;
  gsize max;
  ReadDone done;
  gpointer user;
} GtkRead;

static void gtk_read_unref(GtkRead *j) {
  if (--j->refs == 0)
    g_free(j);
}

static void gtk_read_end(GtkRead *j, const guchar *d, gsize n) {
  if (j->ended)
    return;
  j->ended = TRUE;
  if (j->timer) {
    g_source_remove(j->timer);
    j->timer = 0;
    j->refs--;
  }
  j->done((guint8 *)d, n, j->user);
}

static void gtk_read_got(GtkClipboard *cb, GtkSelectionData *sd, gpointer d) {
  (void)cb;
  GtkRead *j = d;
  gint n = sd ? gtk_selection_data_get_length(sd) : -1;
  const guchar *p = sd ? gtk_selection_data_get_data(sd) : NULL;
  gboolean ok = p && n > 0 && (gsize)n <= j->max;
  gtk_read_end(j, ok ? p : NULL, ok ? (gsize)n : 0);
  gtk_read_unref(j);
}

static gboolean gtk_read_timeout(gpointer d) {
  GtkRead *j = d;
  j->timer = 0;
  j->refs--;
  gtk_read_end(j, NULL, 0);
  if (j->refs == 0)
    g_free(j);
  return G_SOURCE_REMOVE;
}

static gboolean gtk_receive(const char *mime, gsize max, ReadDone done,
                            gpointer user) {
  GtkRead *j = g_new0(GtkRead, 1);
  j->refs = 2;
  j->max = max;
  j->done = done;
  j->user = user;
  j->timer = g_timeout_add(READ_TIMEOUT_MS, gtk_read_timeout, j);
  gtk_clipboard_request_contents(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD),
                                 gdk_atom_intern(mime, FALSE), gtk_read_got, j);
  return TRUE;
}

static gboolean clip_receive(const char *mime, gsize max, ReadDone done,
                             gpointer user) {
  if (sel_offer && !sel_offer->proxy)
    return gtk_receive(mime, max, done, user);
  int p[2];
  if (!sel_offer || pipe2(p, O_CLOEXEC) != 0)
    return FALSE;
  wl_proxy_marshal_flags(sel_offer->proxy, 0, NULL,
                         wl_proxy_get_version(sel_offer->proxy), 0, mime, p[1]);
  wl_flush();
  close(p[1]);
  g_unix_set_fd_nonblocking(p[0], TRUE, NULL);
  ReadJob *j = g_new0(ReadJob, 1);
  j->fd = p[0];
  j->buf = g_byte_array_new();
  j->max = max;
  j->done = done;
  j->user = user;
  j->watch = g_unix_fd_add(p[0], G_IO_IN | G_IO_HUP | G_IO_ERR, read_more, j);
  j->timer = g_timeout_add(READ_TIMEOUT_MS, read_timeout, j);
  return TRUE;
}

static gboolean offer_has(const Offer *of, const char *mime) {
  for (guint i = 0; i < of->mimes->len; i++)
    if (g_str_equal(of->mimes->pdata[i], mime))
      return TRUE;
  return FALSE;
}

/* One look at the clipboard: text, an image or a list of files. */
typedef struct Fetch Fetch;
typedef void (*FetchDone)(Fetch *f);
struct Fetch {
  guint serial;
  gboolean secret; /* marked as a password by its source */
  gboolean hidden; /* secret and not read */
  gboolean found;
  Kind kind;
  char *text; /* text, or URIs one per line */
  GBytes *png;
  int w, h;
  int stage;
  char *uri_mime, *image_mime, *text_mime;
  gboolean too_big; /* an image whose header claims too many pixels */
  FetchDone done;
};

static void fetch_free(Fetch *f) {
  if (!f)
    return;
  wipe_free(f->text);
  if (f->png)
    g_bytes_unref(f->png);
  g_free(f->uri_mime);
  g_free(f->image_mime);
  g_free(f->text_mime);
  g_free(f);
}

static gsize max_item_bytes(void) {
  return (gsize)cfg.max_item_mib * 1024 * 1024;
}

static gboolean parse_uri_list(const guint8 *d, gsize n, char **out) {
  char *s = g_strndup((const char *)d, n);
  char **lines = g_strsplit(s, "\n", -1);
  GString *res = g_string_new(NULL);
  gboolean ok = TRUE;
  guint count = 0;
  for (char **l = lines; *l && ok; l++) {
    g_strchomp(*l); /* drops the \r of \r\n */
    if (!**l || **l == '#')
      continue;
    if (!valid_file_uri(*l) || ++count > 10000)
      ok = FALSE;
    else
      g_string_append_printf(res, "%s%s", res->len ? "\n" : "", *l);
  }
  g_strfreev(lines);
  g_free(s);
  if (ok && count) {
    *out = g_string_free(res, FALSE);
    return TRUE;
  }
  g_string_free(res, TRUE);
  return FALSE;
}

static gboolean image_from(const guint8 *d, gsize n, Fetch *f) {
  /* PNG is kept as it is; JPEG is converted. Nothing is decoded before its
   * header says it is small enough. */
  int w = 0, h = 0;
  GBytes *b = g_bytes_new_static(d, n);
  gboolean png = png_size(b, &w, &h);
  g_bytes_unref(b);
  if (!png && !jpeg_size(d, n, &w, &h))
    return FALSE;
  if (!pixels_ok(w, h)) {
    f->too_big = TRUE;
    return FALSE;
  }
  GdkPixbufLoader *l =
      gdk_pixbuf_loader_new_with_type(png ? "png" : "jpeg", NULL);
  if (!l)
    return FALSE;
  gboolean wrote = gdk_pixbuf_loader_write(l, d, n, NULL);
  gboolean closed = gdk_pixbuf_loader_close(l, NULL);
  GdkPixbuf *pb = wrote && closed ? gdk_pixbuf_loader_get_pixbuf(l) : NULL;
  if (pb) {
    f->png = g_bytes_new(d, n);
    if (!png_size(f->png, &f->w, &f->h)) { /* not a PNG: convert */
      g_bytes_unref(f->png);
      f->png = NULL;
      gchar *buf = NULL;
      gsize len = 0;
      if (gdk_pixbuf_save_to_buffer(pb, &buf, &len, "png", NULL, NULL)) {
        f->png = g_bytes_new_take(buf, len);
        if (!png_size(f->png, &f->w, &f->h))
          g_clear_pointer(&f->png, g_bytes_unref);
      }
    }
  }
  g_object_unref(l);
  return f->png != NULL;
}

static void fetch_step(Fetch *f);

static void fetch_got(guint8 *d, gsize n, gpointer user) {
  Fetch *f = user;
  int stage = f->stage - 1;
  if (f->serial != sel_serial) { /* the clipboard changed meanwhile */
    f->done(f);
    return;
  }
  if (d && n) {
    if (stage == 0 && parse_uri_list(d, n, &f->text)) {
      f->kind = KIND_FILES;
    } else if (stage == 1 && image_from(d, n, f)) {
      f->kind = KIND_IMAGE;
    } else if (stage == 2) {
      gsize k = 0; /* a NUL would end the register early on the next read */
      while (k < n && d[k])
        k++;
      if (k)
        f->text = g_utf8_make_valid((const char *)d, (gssize)k);
      f->kind = KIND_TEXT;
    }
    if (f->text || f->png) {
      f->found = TRUE;
      f->done(f);
      return;
    }
  }
  fetch_step(f);
}

/* Files first (a copied file is also offered as text), then an image, then
 * text. */
static void fetch_step(Fetch *f) {
  while (f->stage < 3) {
    int s = f->stage++;
    const char *mime = s == 0   ? f->uri_mime
                       : s == 1 ? f->image_mime
                                : f->text_mime;
    if (mime && clip_receive(mime, max_item_bytes(), fetch_got, f))
      return;
  }
  f->done(f);
}

static void fetch_start(gboolean read_secret, FetchDone done) {
  Fetch *f = g_new0(Fetch, 1);
  f->serial = sel_serial;
  f->done = done;
  if (!sel_offer) {
    done(f);
    return;
  }
  f->secret = offer_has(sel_offer, "x-kde-passwordManagerHint");
  if (offer_has(sel_offer, "text/uri-list"))
    f->uri_mime = g_strdup("text/uri-list");
  for (guint i = 0; i < sel_offer->mimes->len; i++) {
    const char *m = sel_offer->mimes->pdata[i];
    if (!f->image_mime &&
        (g_str_equal(m, "image/jpeg") || g_str_equal(m, "image/jpg")))
      f->image_mime = g_strdup(m);
    if (g_str_equal(m, "image/png")) {
      g_free(f->image_mime);
      f->image_mime = g_strdup(m);
    }
  }
  for (size_t i = 0; i < G_N_ELEMENTS(text_mimes) && !f->text_mime; i++)
    if (offer_has(sel_offer, text_mimes[i]))
      f->text_mime = g_strdup(text_mimes[i]);
  if (f->secret && !read_secret) {
    f->hidden = TRUE;
    f->found = f->text_mime || f->image_mime;
    done(f);
    return;
  }
  fetch_step(f);
}

/* Without data-control the clipboard's types come from GTK: asked whenever
 * our window gets the focus (the only time Wayland shows them to us) and
 * whenever GTK sees the clipboard change. */
static guint gtk_offer_ask;  /* the latest request; older answers are stale */
static gboolean pin_pending; /* pin once the clipboard has been read */
static guint pin_timer;
static void pin_clipboard(void);

static gboolean pin_settled(gpointer d) {
  (void)d;
  pin_timer = 0;
  pin_pending = FALSE;
  pin_clipboard();
  return G_SOURCE_REMOVE;
}

static void gtk_offer_got(GtkClipboard *cb, GdkAtom *atoms, gint n,
                          gpointer d) {
  (void)cb;
  if (GPOINTER_TO_UINT(d) != gtk_offer_ask)
    return;
  Offer *of = NULL;
  if (atoms && n > 0) {
    of = g_new0(Offer, 1);
    of->mimes = g_ptr_array_new_with_free_func(g_free);
    for (gint i = 0; i < n && i < 128; i++)
      g_ptr_array_add(of->mimes, gdk_atom_name(atoms[i]));
  }
  offer_free(sel_offer);
  sel_offer = of;
  sel_serial++;
  if (pin_pending) { /* focus and clipboard arrive in a burst: let it settle */
    if (pin_timer)
      g_source_remove(pin_timer);
    pin_timer = g_timeout_add(250, pin_settled, NULL);
  }
  if (!clip_idle)
    clip_idle = g_idle_add(clip_changed_idle, NULL);
}

static void gtk_offer_refresh(void) {
  if (dc_device)
    return;
  gtk_clipboard_request_targets(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD),
                                gtk_offer_got,
                                GUINT_TO_POINTER(++gtk_offer_ask));
}

/* While we are not focused the compositor hides the clipboard from us, so
 * what we saw last may be stale: forget it. */
static void gtk_offer_forget(void) {
  if (dc_device || !sel_offer)
    return;
  gtk_offer_ask++;
  offer_free(sel_offer);
  sel_offer = NULL;
  sel_serial++;
}

static void on_owner_change(GtkClipboard *cb, GdkEvent *e, gpointer d) {
  (void)cb;
  (void)e;
  (void)d;
  gtk_offer_refresh();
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
    if (!warned && has_kwin)
      g_message("velloreg: KWin blur is not available (is the Blur desktop "
                "effect enabled?)");
    warned = TRUE;
    return;
  }
  struct wl_surface *surf = gdk_wayland_window_get_wl_surface(gw);
  if (!surf)
    return;
  if (!cfg.blur) { /* turned off in the settings */
    if (blur_obj && blur_surface == surf) {
      wl_proxy_marshal_flags(blur_mgr, 1, NULL, 1, 0, surf); /* unset */
      gtk_widget_queue_draw(win);
    }
    blur_release();
    return;
  }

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
  int rad = MIN(cfg.radius, MIN(w, h) / 2);
  if (blur_region)
    wl_region_destroy(blur_region);
  /* Rounded-rect region, one row at a time in the corners. */
  blur_region = wl_compositor_create_region(wl_comp);
  for (int y = 0; y < rad; y++) {
    double dy = rad - y - 0.5;
    int inset = (int)ceil(rad - sqrt(rad * rad - dy * dy));
    wl_region_add(blur_region, inset, y, w - 2 * inset, 1);
    wl_region_add(blur_region, inset, h - 1 - y, w - 2 * inset, 1);
  }
  wl_region_add(blur_region, 0, rad, w, h - 2 * rad);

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
  if (popup_visible())
    blur_apply();
  return G_SOURCE_REMOVE;
}

static void blur_soon(void) {
  if (blur_retry)
    g_source_remove(blur_retry);
  blur_retry = g_timeout_add(150, blur_retry_cb, NULL);
}

/* The blur region is in surface pixels: redo it whenever the size changes. */
static void on_win_size(GtkWidget *w, GdkRectangle *a, gpointer d) {
  (void)w;
  (void)d;
  static int last_w, last_h;
  if (a->width == last_w && a->height == last_h)
    return;
  last_w = a->width;
  last_h = a->height;
  blur_soon();
}

/* ---- Look: Dracula palette, Velloware identity ---- */
/* @A@ accent as r,g,b  @AH@ accent as #hex  @BG@ background alpha
 * @R@ corner radius */
static const char css_template[] =
    "window.velloreg { background-color: transparent; }\n"
    ".vr-frame { background-color: rgba(40,42,54,@BG@); color: #f8f8f2;"
    "  border-radius: @R@px; border: 1px solid rgba(@A@,0.30);"
    "  padding: 8px; }\n"
    ".vr-frame list, .vr-frame list row, .vr-frame scrolledwindow,"
    ".vr-frame viewport, .vr-frame stack, .vr-frame textview,"
    ".vr-frame textview text { background-color: transparent; }\n"
    ".vr-frame list, .vr-frame scrolledwindow, .vr-frame viewport"
    "  { border: none; box-shadow: none; }\n"
    ".vr-frame entry, .vr-frame .editbox, .vr-settings entry {"
    "  background-color: rgba(25,26,33,0.55);"
    "  color: #f8f8f2; border: 1px solid rgba(98,114,164,0.55);"
    "  border-radius: 6px; box-shadow: none; caret-color: #ff79c6; }\n"
    ".vr-frame entry:focus, .vr-settings entry:focus"
    "  { border-color: @AH@; }\n"
    ".vr-frame .editbox { padding: 6px; }\n"
    ".vr-frame list row { border-radius: 8px; padding: 6px 8px;"
    "  margin: 1px 0; color: #f8f8f2; }\n"
    ".vr-frame list row:hover { background-color: rgba(@A@,0.14); }\n"
    ".vr-frame list row:selected, .vr-frame list row:selected:focus"
    "  { background-color: rgba(@A@,0.30); }\n"
    ".vr-frame .reg { font-family: monospace; font-weight: bold;"
    "  color: @AH@; background-color: rgba(@A@,0.13);"
    "  border-radius: 5px; padding: 2px 6px; min-width: 22px; }\n"
    ".vr-frame .reg.secret { color: #ff79c6;"
    "  background-color: rgba(255,121,198,0.13); }\n"
    ".vr-frame .title { font-weight: bold; }\n"
    ".vr-frame .preview { color: #8b97c6; font-family: monospace;"
    "  font-size: smaller; }\n"
    ".vr-frame .actions button { min-width: 24px; min-height: 24px;"
    "  padding: 2px; border-radius: 5px; }\n"
    /* Flat buttons look the same whatever the GTK theme (Breeze, Adwaita) */
    ".vr-frame button.flat, .vr-frame .actions button { background-image: none;"
    "  background-color: transparent; border-color: transparent;"
    "  box-shadow: none; text-shadow: none; -gtk-icon-shadow: none; }\n"
    ".vr-frame button.flat:hover, .vr-frame .actions button:hover"
    "  { background-color: rgba(@A@,0.25); }\n"
    ".vr-frame .actions button.armed { background-image: none;"
    "  background-color: rgba(255,85,85,0.45); }\n"
    ".vr-frame .placeholder { color: #8b97c6; font-family: monospace;"
    "  padding: 40px 12px; }\n"
    ".vr-frame .heading { font-family: monospace; font-weight: bold;"
    "  color: @AH@; margin: 4px 2px 8px 2px; }\n"
    ".vr-frame .footer { font-family: monospace; font-size: smaller;"
    "  color: #6272a4; padding-top: 6px; margin-top: 6px;"
    "  border-top: 1px solid rgba(98,114,164,0.28); }\n"
    ".vr-frame .footer .warn { color: #ffb86c; }\n"
    ".vr-frame .vr-error { color: #ff5555; }\n"
    ".vr-frame button.text-button { background-image: none; box-shadow: none;"
    "  background-color: #343746; color: #f8f8f2;"
    "  border: 1px solid rgba(98,114,164,0.55); }\n"
    ".vr-frame button.text-button:hover { background-color: rgba(@A@,0.25); }\n"
    ".vr-frame button.suggested-action, .vr-settings button.suggested-action"
    "  { background-image: none; background-color: @AH@; color: #282a36;"
    "  border-color: @AH@; }\n"
    ".vr-frame check:checked { background-image: none;"
    "  background-color: #ff79c6; border-color: #ff79c6; }\n"
    ".vr-frame .clipbar { background-image: none; box-shadow: none;"
    "  background-color: rgba(@A@,0.07); border: 1px dashed rgba(@A@,0.45);"
    "  border-radius: 8px; padding: 5px 8px; margin: 2px 0 2px 0; }\n"
    ".vr-frame .clipbar:hover { background-color: rgba(@A@,0.18); }\n"
    ".vr-frame .clipbar:disabled { border-style: solid;"
    "  border-color: rgba(98,114,164,0.30); background-color: transparent; }\n"
    ".vr-frame .cliptag { font-family: monospace; font-size: smaller;"
    "  color: #ff79c6; font-weight: bold; }\n"
    ".vr-frame .pin { font-family: monospace; font-weight: bold;"
    "  color: @AH@; }\n"
    ".vr-frame .clipbar:disabled .pin { color: #6272a4; }\n"
    ".vr-frame button, .vr-frame image { color: #f8f8f2; }\n"
    ".vr-frame .clipbar image, .vr-frame .kind { color: @AH@; }\n"
    ".vr-frame .clipbar:disabled image { color: #6272a4; }\n"
    ".vr-frame .media { font-family: monospace; font-size: smaller;"
    "  color: #8b97c6; }\n";

/* Same tokens, for the settings window. */
static const char css_settings[] =
    "window.vr-settings, window.vr-settings .vr-page"
    "  { background-color: #282a36; color: #f8f8f2; }\n"
    ".vr-settings headerbar { background-image: none; box-shadow: none;"
    "  background-color: #21222c; color: #f8f8f2;"
    "  border-bottom: 1px solid rgba(@A@,0.35); }\n"
    ".vr-settings stackswitcher button { background-image: none;"
    "  box-shadow: none; font-family: monospace; color: #8b97c6;"
    "  background-color: transparent; border-color: rgba(98,114,164,0.4); }\n"
    ".vr-settings stackswitcher button:checked { color: #f8f8f2;"
    "  background-color: rgba(@A@,0.35); border-color: @AH@; }\n"
    ".vr-settings .vr-row { padding: 9px 2px;"
    "  border-bottom: 1px solid rgba(98,114,164,0.18); }\n"
    ".vr-settings .title { font-weight: bold; }\n"
    ".vr-settings .hint { color: #8b97c6; font-size: smaller; }\n"
    ".vr-settings .heading { font-family: monospace; font-weight: bold;"
    "  color: @AH@; margin-top: 14px; }\n"
    ".vr-settings .mono { font-family: monospace; }\n"
    ".vr-settings .key { font-family: monospace; font-weight: bold;"
    "  min-width: 150px; }\n"
    ".vr-settings .recording { background-image: none;"
    "  background-color: rgba(255,121,198,0.35); }\n"
    ".vr-settings button, .vr-settings spinbutton { background-image: none;"
    "  box-shadow: none; background-color: #343746; color: #f8f8f2;"
    "  border: 1px solid rgba(98,114,164,0.55); border-radius: 6px; }\n"
    ".vr-settings button:hover { background-color: rgba(@A@,0.25); }\n"
    ".vr-settings headerbar button { border-color: transparent;"
    "  background-color: transparent; }\n"
    ".vr-settings spinbutton entry { background-color: transparent;"
    "  border: none; color: #f8f8f2; }\n"
    ".vr-settings spinbutton button { border-radius: 0; border-style: none;"
    "  border-left: 1px solid rgba(98,114,164,0.35);"
    "  background-color: transparent; }\n"
    ".vr-settings switch { background-image: none; background-color: #44475a;"
    "  border-color: rgba(98,114,164,0.55); }\n"
    ".vr-settings switch slider { background-image: none;"
    "  background-color: #f8f8f2; border-color: transparent; }\n"
    ".vr-settings scale trough { background-color: #44475a; }\n"
    ".vr-settings scale highlight { background-image: none;"
    "  background-color: @AH@; }\n"
    ".vr-settings switch:checked { background-image: none;"
    "  background-color: @AH@; }\n"
    ".vr-settings .vr-error { color: #ff5555; }\n"
    ".vr-settings .vr-ok { color: #50fa7b; }\n"
    ".vr-settings .wordmark { font-family: monospace; font-size: 26px; }\n";

static GtkCssProvider *css_prov;

static void load_css(void) {
  GdkRGBA a;
  if (!gdk_rgba_parse(&a, cfg.accent))
    gdk_rgba_parse(&a, "#bd93f9");
  char rgb[32], hex[8], bg[16], rad[8];
  g_snprintf(rgb, sizeof rgb, "%d,%d,%d", (int)lround(a.red * 255),
             (int)lround(a.green * 255), (int)lround(a.blue * 255));
  g_snprintf(hex, sizeof hex, "#%02x%02x%02x", (int)lround(a.red * 255),
             (int)lround(a.green * 255), (int)lround(a.blue * 255));
  /* With nothing to blur the background, see-through text is hard to read. */
  int opacity = blur_mgr ? cfg.opacity : MAX(cfg.opacity, 96);
  g_ascii_formatd(bg, sizeof bg, "%.2f", opacity / 100.0);
  g_snprintf(rad, sizeof rad, "%d", cfg.radius);

  GString *s = g_string_new(css_template);
  g_string_append(s, css_settings);
  g_string_replace(s, "@AH@", hex, 0);
  g_string_replace(s, "@A@", rgb, 0);
  g_string_replace(s, "@BG@", bg, 0);
  g_string_replace(s, "@R@", rad, 0);

  if (!css_prov) {
    css_prov = gtk_css_provider_new();
    gtk_style_context_add_provider_for_screen(
        gdk_screen_get_default(), GTK_STYLE_PROVIDER(css_prov),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  }
  GError *err = NULL;
  if (!gtk_css_provider_load_from_data(css_prov, s->str, -1, &err)) {
    g_warning("velloreg: CSS error: %s", err->message);
    g_error_free(err);
  }
  g_string_free(s, TRUE);
}

static void update_brand(void) {
  if (!brand_lbl)
    return;
  char *m = g_markup_printf_escaped(
      "<span foreground='%s' weight='bold'>vello</span>"
      "<span foreground='#f8f8f2' weight='bold'>reg</span>"
      "<span foreground='#ff79c6'>_</span>",
      valid_accent(cfg.accent) ? cfg.accent : "#bd93f9");
  gtk_label_set_markup(GTK_LABEL(brand_lbl), m);
  g_free(m);
}

/* ---- Popup placement and toggling ---- */
static void place_popup(Place p, int x, int y, gboolean have_pos) {
  if (!gtk_layer_is_supported())
    return;
  GtkWindow *w = GTK_WINDOW(win);
  GdkDisplay *dpy = gdk_display_get_default();
  GdkMonitor *mon = have_pos ? gdk_display_get_monitor_at_point(dpy, x, y)
                             : gdk_display_get_primary_monitor(dpy);
  if (!mon)
    mon = gdk_display_get_monitor(dpy, 0);
  if (!mon)
    return;
  GdkRectangle g;
  gdk_monitor_get_geometry(mon, &g);
  gtk_layer_set_monitor(w, mon);
  static const GtkLayerShellEdge edges[] = {
      GTK_LAYER_SHELL_EDGE_LEFT, GTK_LAYER_SHELL_EDGE_RIGHT,
      GTK_LAYER_SHELL_EDGE_TOP, GTK_LAYER_SHELL_EDGE_BOTTOM};
  for (size_t i = 0; i < G_N_ELEMENTS(edges); i++) {
    gtk_layer_set_anchor(w, edges[i], FALSE);
    gtk_layer_set_margin(w, edges[i], 0);
  }
  int W = cfg.width, H = cfg.height;

  if (p == PLACE_CENTER) { /* no anchor: centered on the monitor */
    gtk_layer_set_exclusive_zone(w, 0);
    return;
  }
  if (p == PLACE_POINTER && have_pos) {
    /* Top-left corner at the pointer, flipped when it would not fit. Panels
     * are ignored here so the popup lands exactly at the pointer. */
    gtk_layer_set_exclusive_zone(w, -1);
    int left = x - g.x, top = y - g.y;
    if (left + W > g.width - 4)
      left -= W;
    if (top + H > g.height - 4)
      top -= H;
    left = CLAMP(left, 4, MAX(4, g.width - W - 4));
    top = CLAMP(top, 4, MAX(4, g.height - H - 4));
    gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_LEFT, left);
    gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_TOP, top);
    return;
  }

  /* Next to the tray: against the panel's edge, below or above it. */
  gtk_layer_set_exclusive_zone(w, 0);
  gboolean top = !have_pos || (y - g.y) < g.height / 2;
  GtkLayerShellEdge vedge =
      top ? GTK_LAYER_SHELL_EDGE_TOP : GTK_LAYER_SHELL_EDGE_BOTTOM;
  gtk_layer_set_anchor(w, vedge, TRUE);
  gtk_layer_set_margin(w, vedge, cfg.gap);
  if (have_pos) {
    int left = x - g.x - W / 2;
    if (left > g.width - W - 8)
      left = g.width - W - 8;
    if (left < 8)
      left = 8;
    gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_LEFT, left);
  } else {
    gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_RIGHT, 8);
  }
}

static Fetch *cur; /* what the clipboard bar shows (never secret contents) */

static void clear_editor_fields(void) {
  gtk_entry_set_text(GTK_ENTRY(ed_pass), "");
  gtk_entry_set_text(GTK_ENTRY(ed_name), "");
  gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(ed_text)), "",
                           -1);
  gtk_image_clear(GTK_IMAGE(ed_media_img));
  gtk_label_set_text(GTK_LABEL(ed_media_lbl), "");
  g_clear_pointer(&edit_orig_label, g_free);
  g_clear_pointer(&edit_media_text, wipe_free);
  g_clear_pointer(&edit_media_png, g_bytes_unref);
}

static void show_popup(Place p, int x, int y, gboolean have_pos) {
  if (p == PLACE_TRAY) {
    if (have_pos) {
      last_x = x;
      last_y = y;
    } else if (last_x >= 0) {
      x = last_x;
      y = last_y;
      have_pos = TRUE;
    }
  }
  if (reload_pending || disk_changed())
    store_reload();
  place_popup(p, x, y, have_pos);
  gtk_entry_set_text(GTK_ENTRY(search), "");
  gtk_stack_set_visible_child_name(GTK_STACK(stack), "list");
  gtk_list_box_unselect_all(GTK_LIST_BOX(listbox));
  update_status();
  GdkDisplay *dpy = gdk_display_get_default();
  if (activation_token && GDK_IS_WAYLAND_DISPLAY(dpy)) /* a shortcut's token */
    gdk_wayland_display_set_startup_notification_id(dpy, activation_token);
  g_clear_pointer(&activation_token, g_free);
  gtk_widget_show(win);
  gtk_window_present(GTK_WINDOW(win));
  gtk_widget_grab_focus(search);
  clipbar_refresh();
  blur_soon();
}

static void hide_popup(void) {
  if (!popup_visible())
    return;
  clear_editor_fields(); /* never keep a typed secret around */
  g_clear_pointer(&cur, fetch_free);
  gtk_widget_hide(win);
  gtk_offer_forget();
  last_hide = g_get_monotonic_time();
}

static void toggle_popup(Place p, int x, int y, gboolean have_pos) {
  if (popup_visible()) {
    hide_popup();
    return;
  }
  /* Clicking the tray icon steals focus (closing us) before Activate lands. */
  if (g_get_monotonic_time() - last_hide < 350 * 1000)
    return;
  show_popup(p, x, y, have_pos);
}

static gboolean on_focus_out(GtkWidget *w, GdkEvent *e, gpointer d) {
  (void)w;
  (void)e;
  (void)d;
  hide_popup();
  return FALSE;
}

static gboolean on_focus_in(GtkWidget *w, GdkEvent *e, gpointer d) {
  (void)w;
  (void)e;
  (void)d;
  gtk_offer_refresh(); /* now we may see the clipboard */
  return FALSE;
}

/* ---- Opening at the mouse pointer ----
 * Wayland hides the global pointer position from clients, so a one-line KWin
 * script reads it and calls us back on D-Bus (Pointer.At). */
static const char pointer_js[] =
    "callDBus('" APP_ID "', '" APP_PATH "/pointer', '" APP_ID ".Pointer', "
    "'At', workspace.cursorPos.x + ',' + workspace.cursorPos.y);\n";
static char *pointer_js_path;
static gboolean ptr_waiting;
static guint ptr_timer;

static void ptr_unload(GAsyncReadyCallback then) {
  g_dbus_connection_call(bus, "org.kde.KWin", "/Scripting",
                         "org.kde.kwin.Scripting", "unloadScript",
                         g_variant_new("(s)", POINTER_PLUGIN), NULL,
                         G_DBUS_CALL_FLAGS_NONE, 1000, NULL, then, NULL);
}

static void ptr_finish(gboolean have, int x, int y) {
  if (!ptr_waiting)
    return;
  ptr_waiting = FALSE;
  if (ptr_timer) {
    g_source_remove(ptr_timer);
    ptr_timer = 0;
  }
  ptr_unload(NULL);
  show_popup(have ? PLACE_POINTER : PLACE_CENTER, x, y, have);
}

static gboolean ptr_timeout(gpointer d) {
  (void)d;
  ptr_timer = 0;
  g_message("velloreg: KWin did not report the pointer; centering the popup");
  ptr_finish(FALSE, 0, 0);
  return G_SOURCE_REMOVE;
}

static void ptr_failed(GError *e) {
  g_message("velloreg: pointer script: %s", e->message);
  g_error_free(e);
  ptr_finish(FALSE, 0, 0);
}

static void ptr_ran(GObject *src, GAsyncResult *res, gpointer d) {
  (void)d;
  GError *e = NULL;
  GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
  if (!r)
    ptr_failed(e);
  else
    g_variant_unref(r);
}

static void ptr_loaded(GObject *src, GAsyncResult *res, gpointer d) {
  (void)d;
  GError *e = NULL;
  GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
  if (!r) {
    ptr_failed(e);
    return;
  }
  gint32 id = -1;
  g_variant_get(r, "(i)", &id);
  g_variant_unref(r);
  if (id < 0 || !ptr_waiting) {
    ptr_finish(FALSE, 0, 0);
    return;
  }
  char *path = g_strdup_printf("/Scripting/Script%d", id);
  g_dbus_connection_call(bus, "org.kde.KWin", path, "org.kde.kwin.Script",
                         "run", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL,
                         ptr_ran, NULL);
  g_free(path);
}

static void ptr_unloaded(GObject *src, GAsyncResult *res, gpointer d) {
  (void)d;
  GVariant *r =
      g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
  if (r)
    g_variant_unref(r);
  g_dbus_connection_call(bus, "org.kde.KWin", "/Scripting",
                         "org.kde.kwin.Scripting", "loadScript",
                         g_variant_new("(ss)", pointer_js_path, POINTER_PLUGIN),
                         G_VARIANT_TYPE("(i)"), G_DBUS_CALL_FLAGS_NONE, 1000,
                         NULL, ptr_loaded, NULL);
}

static void toggle_at_pointer(void) {
  if (popup_visible()) {
    hide_popup();
    return;
  }
  if (ptr_waiting)
    return;
  if (!bus || !pointer_js_path) { /* not KDE: the desktop places windows */
    toggle_popup(PLACE_CENTER, 0, 0, FALSE);
    return;
  }
  ptr_waiting = TRUE;
  ptr_timer = g_timeout_add(POINTER_TIMEOUT_MS, ptr_timeout, NULL);
  ptr_unload(ptr_unloaded); /* a stale copy would block loading */
}

static const char pointer_xml[] =
    "<node><interface name='" APP_ID ".Pointer'>"
    "<method name='At'><arg name='xy' type='s' direction='in'/></method>"
    "</interface></node>";

static void pointer_method(GDBusConnection *c, const gchar *sender,
                           const gchar *path, const gchar *iface,
                           const gchar *method, GVariant *params,
                           GDBusMethodInvocation *inv, gpointer d) {
  (void)c;
  (void)sender;
  (void)path;
  (void)iface;
  (void)method;
  (void)d;
  const char *xy = NULL;
  g_variant_get(params, "(&s)", &xy);
  char *end = NULL;
  gint64 x = g_ascii_strtoll(xy, &end, 10);
  gint64 y = end && *end == ',' ? g_ascii_strtoll(end + 1, NULL, 10) : 0;
  g_dbus_method_invocation_return_value(inv, NULL);
  /* Only an answer we asked for moves the popup. */
  if (ptr_waiting && end && *end == ',' && ABS(x) < 1000000 && ABS(y) < 1000000)
    ptr_finish(TRUE, (int)x, (int)y);
}

static const GDBusInterfaceVTable pointer_vtable = {
    pointer_method, NULL, NULL, {0}};

static void pointer_start(void) {
  GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(pointer_xml, NULL);
  g_dbus_connection_register_object(bus, APP_PATH "/pointer",
                                    info->interfaces[0], &pointer_vtable, NULL,
                                    NULL, NULL);
  g_dbus_node_info_unref(info);
  char *p =
      g_build_filename(g_get_user_runtime_dir(), APP_NAME "-pointer.js", NULL);
  if (g_file_set_contents_full(p, pointer_js, -1,
                               G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL))
    pointer_js_path = p;
  else
    g_free(p);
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

/* PNG -> thumbnail at the window's scale, as a widget. */
static GdkPixbuf *png_thumb(GBytes *png, int maxw, int maxh) {
  int pw = 0, ph = 0;
  if (!png || !png_size(png, &pw, &ph) || !pixels_ok(pw, ph))
    return NULL; /* too big to decode: the row shows an icon instead */
  GdkPixbufLoader *l = gdk_pixbuf_loader_new_with_type("png", NULL);
  if (!l)
    return NULL;
  gsize n = 0;
  const guchar *d = g_bytes_get_data(png, &n);
  gboolean wrote = gdk_pixbuf_loader_write(l, d, n, NULL);
  gboolean closed = gdk_pixbuf_loader_close(l, NULL);
  GdkPixbuf *pb = wrote && closed ? gdk_pixbuf_loader_get_pixbuf(l) : NULL;
  GdkPixbuf *out = NULL;
  if (pb) {
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    double s = MIN(1.0, MIN((double)maxw / w, (double)maxh / h));
    out = gdk_pixbuf_scale_simple(pb, MAX(1, (int)(w * s)),
                                  MAX(1, (int)(h * s)), GDK_INTERP_BILINEAR);
  }
  g_object_unref(l);
  return out;
}

static GtkWidget *image_widget(GdkPixbuf *pb, int scale) {
  cairo_surface_t *cs = gdk_cairo_surface_create_from_pixbuf(pb, scale, NULL);
  GtkWidget *img = gtk_image_new_from_surface(cs);
  cairo_surface_destroy(cs);
  gtk_style_context_add_class(gtk_widget_get_style_context(img), "thumb");
  return img;
}

static GtkWidget *item_thumb(Item *it) {
  int sc = gtk_widget_get_scale_factor(win);
  if (!it->thumb || it->thumb_scale != sc) {
    if (it->thumb)
      g_object_unref(it->thumb);
    it->thumb = png_thumb(it->png, THUMB_W * sc, THUMB_H * sc);
    it->thumb_scale = sc;
  }
  return it->thumb ? image_widget(it->thumb, sc) : NULL;
}

/* First file of a files register: its name and folder. */
static void files_head(const char *uris, char **name, char **dir) {
  char *nl = strchr(uris, '\n');
  char *u = nl ? g_strndup(uris, (gsize)(nl - uris)) : g_strdup(uris);
  char *path = g_filename_from_uri(u, NULL, NULL);
  g_free(u);
  *name = path ? g_path_get_basename(path) : g_strdup("file");
  char *d = path ? g_path_get_dirname(path) : g_strdup("");
  *dir = tilde(d);
  g_free(d);
  g_free(path);
}

static char *size_text(gsize n) {
  return n < 1024 * 1024 ? g_strdup_printf("%zu KiB", (n + 1023) / 1024)
                         : g_strdup_printf("%.1f MiB", n / 1048576.0);
}

/* Title and preview line of a register (or of the clipboard). */
static void describe(Kind kind, gboolean secret, const char *label,
                     const char *text, GBytes *png, int w, int h, char **title,
                     char **prev) {
  char *o = NULL;
  if (kind == KIND_IMAGE) {
    gsize n = png ? g_bytes_get_size(png) : 0;
    char *sz = size_text(n);
    *title = g_strdup(label[0] ? label : "image");
    *prev = secret ? g_strdup("•••••••• · secret image")
                   : g_strdup_printf("%d×%d · %s", w, h, sz);
    g_free(sz);
  } else if (kind == KIND_FILES) {
    char *name, *dir;
    files_head(text, &name, &dir);
    guint n = count_lines(text);
    *title = g_strdup(label[0] ? label : name);
    *prev = secret  ? g_strdup("•••••••• · secret files")
            : n > 1 ? g_strdup_printf("%u files · %s", n, dir)
                    : g_strdup_printf("file · %s", dir);
    g_free(name);
    g_free(dir);
  } else {
    *title = g_strdup(label[0] ? label
                      : secret ? "(unnamed)"
                               : first_line(text, &o));
    g_clear_pointer(&o, g_free);
    *prev = secret     ? g_strdup("•••••••• · secret")
            : label[0] ? g_strdup(first_line(text, &o))
                       : NULL;
    g_free(o);
  }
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

/* Delete needs a second click within 3 s (unless turned off). */
static void on_delete(GtkButton *b, gpointer d) {
  (void)d;
  guint i = row_index(GTK_WIDGET(b));
  if (i >= items->len)
    return;
  if (cfg.confirm_delete && armed_delete != (int)i) {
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
  clipbar_refresh();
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

static GtkWidget *small_label(const char *text, const char *cls) {
  GtkWidget *l = gtk_label_new(text);
  gtk_label_set_xalign(GTK_LABEL(l), 0);
  gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
  if (cls)
    gtk_style_context_add_class(gtk_widget_get_style_context(l), cls);
  return l;
}

/* A label's natural width is its whole text, even when it ellipsizes or
 * wraps, and the popup window takes its children's natural width: one long
 * line copied from a terminal would stretch it past the configured width.
 * Labels outside the scrolled list therefore ask for no width of their own
 * and take what the layout gives them. */
static GtkWidget *fit_label(GtkWidget *l) {
  gtk_label_set_max_width_chars(GTK_LABEL(l), 1);
  return l;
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

  if (it->kind == KIND_IMAGE && !it->secret) {
    GtkWidget *t = item_thumb(it);
    if (!t)
      t = gtk_image_new_from_icon_name("image-x-generic-symbolic",
                                       GTK_ICON_SIZE_LARGE_TOOLBAR);
    gtk_widget_set_valign(t, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(h), t, FALSE, FALSE, 0);
  } else if (it->kind == KIND_FILES) {
    GtkWidget *t = gtk_image_new_from_icon_name(
        count_lines(it->text) > 1 ? "folder-documents-symbolic"
                                  : "text-x-generic-symbolic",
        GTK_ICON_SIZE_LARGE_TOOLBAR);
    gtk_style_context_add_class(gtk_widget_get_style_context(t), "kind");
    gtk_widget_set_valign(t, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(h), t, FALSE, FALSE, 0);
  }

  GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
  gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
  char *title = NULL, *prev = NULL;
  describe(it->kind, it->secret, it->label, it->text, it->png, it->w, it->h,
           &title, &prev);
  gtk_box_pack_start(GTK_BOX(v), small_label(title, "title"), FALSE, FALSE, 0);
  if (prev && prev[0])
    gtk_box_pack_start(GTK_BOX(v), small_label(prev, "preview"), FALSE, FALSE,
                       0);
  g_free(title);
  g_free(prev);
  gtk_box_pack_start(GTK_BOX(h), v, TRUE, TRUE, 0);

  GtkWidget *acts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_style_context_add_class(gtk_widget_get_style_context(acts), "actions");
  gtk_box_pack_start(GTK_BOX(acts),
                     action_button("go-up-symbolic", "move up", idx,
                                   G_CALLBACK(on_move), GINT_TO_POINTER(-1)),
                     FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(acts),
                     action_button("go-down-symbolic", "move down", idx,
                                   G_CALLBACK(on_move), GINT_TO_POINTER(1)),
                     FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(acts),
                     action_button("document-edit-symbolic", "edit", idx,
                                   G_CALLBACK(on_edit), NULL),
                     FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(acts),
                     action_button("edit-delete-symbolic", "delete", idx,
                                   G_CALLBACK(on_delete), NULL),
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

  char *msg = store_broken
                  ? g_strdup_printf("%s has a problem:\n%s.\n\nfix the file; "
                                    "nothing will be overwritten.",
                                    store_shown,
                                    store_error ? store_error : "unknown error")
                  : g_strdup("no registers yet.\nclick + to store r0,\nor pin "
                             "the clipboard above.");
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
    char *hay = it->kind == KIND_FILES   ? uris_as(it->text, URIS_PATHS)
                : it->kind == KIND_IMAGE ? g_strdup("image")
                                         : g_strdup(it->text);
    char *nt = g_utf8_casefold(hay, -1);
    hit = strstr(nt, nq) != NULL;
    g_free(nt);
    g_free(hay);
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
  guint i = row_index(GTK_WIDGET(row));
  gboolean ok = copy_item(i);
  if (ok && cfg.hide_after_copy) {
    hide_popup();
  } else {
    char *m = ok ? g_strdup_printf("r%u copied", i)
                 : g_strdup("could not copy (no clipboard access)");
    flash(m);
    g_free(m);
  }
}

static void on_search_activate(GtkEntry *e, gpointer d) {
  (void)e;
  (void)d;
  GtkListBoxRow *r = first_visible_row();
  if (r)
    on_row_activated(GTK_LIST_BOX(listbox), r, NULL);
}

/* ---- Clipboard bar and pinning ---- */
static int find_same(Kind kind, const char *text, GBytes *png) {
  for (guint i = 0; i < items->len; i++)
    if (same_content(items->pdata[i], kind, text, png))
      return (int)i;
  return -1;
}

static void clipbar_show(Fetch *f) {
  if (!f->found) {
    gtk_widget_hide(clipbar);
    return;
  }
  GList *kids = gtk_container_get_children(GTK_CONTAINER(clip_icon));
  for (GList *l = kids; l; l = l->next)
    gtk_widget_destroy(l->data);
  g_list_free(kids);

  GtkWidget *icon = NULL;
  char *title = NULL, *prev = NULL;
  int same = -1;
  if (f->hidden) {
    icon = gtk_image_new_from_icon_name("dialog-password-symbolic",
                                        GTK_ICON_SIZE_LARGE_TOOLBAR);
    prev = g_strdup("•••••••• · from a password manager");
  } else {
    same = find_same(f->kind, f->text, f->png);
    describe(f->kind, FALSE, "", f->text ? f->text : "", f->png, f->w, f->h,
             &title, &prev);
    if (f->kind == KIND_IMAGE) {
      int sc = gtk_widget_get_scale_factor(win);
      GdkPixbuf *pb = png_thumb(f->png, THUMB_W * sc, THUMB_H * sc);
      if (pb) {
        icon = image_widget(pb, sc);
        g_object_unref(pb);
      }
    } else {
      icon = gtk_image_new_from_icon_name(f->kind == KIND_FILES
                                              ? "text-x-generic-symbolic"
                                              : "edit-paste-symbolic",
                                          GTK_ICON_SIZE_LARGE_TOOLBAR);
    }
    if (f->kind == KIND_TEXT) { /* the text itself is the preview */
      g_free(prev);
      prev = title;
      title = NULL;
    } else if (title) {
      char *both = g_strdup_printf("%s · %s", title, prev);
      g_free(prev);
      prev = both;
    }
  }
  if (icon)
    gtk_container_add(GTK_CONTAINER(clip_icon), icon);
  gtk_label_set_text(GTK_LABEL(clip_prev), prev ? prev : "");
  char *hint = same >= 0   ? g_strdup_printf("in r%d", same)
               : f->secret ? g_strdup("pin as secret")
                           : g_strdup("pin");
  gtk_label_set_text(GTK_LABEL(clip_hint), hint);
  gtk_widget_set_tooltip_text(
      clipbar, same >= 0 ? "already pinned"
                         : "pin what is on the clipboard as a new register");
  gtk_widget_set_sensitive(clipbar, same < 0);
  g_free(hint);
  g_free(title);
  wipe_free(prev);
  gtk_widget_show_all(clip_icon);
  gtk_widget_show(clipbar);
}

static guint clip_fetching; /* serial being fetched for the bar, or 0 */

static void clipbar_fetched(Fetch *f) {
  clip_fetching = 0;
  if (f->serial != sel_serial || !popup_visible() || !cfg.show_clipboard) {
    fetch_free(f);
    if (popup_visible())
      clipbar_refresh();
    return;
  }
  fetch_free(cur);
  cur = f;
  clipbar_show(f);
}

static void clipbar_refresh(void) {
  if (!cfg.show_clipboard || !popup_visible() || !sel_offer || dc_source ||
      gtk_owned) {
    gtk_widget_hide(clipbar); /* off, empty, or our own copy */
    return;
  }
  if (cur && cur->serial == sel_serial) {
    clipbar_show(cur);
    return;
  }
  if (clip_fetching == sel_serial)
    return;
  clip_fetching = sel_serial;
  fetch_start(FALSE, clipbar_fetched);
}

static void pin_fetch(Fetch *f) {
  if (f->too_big && !f->text && !f->png) {
    report("that image is too big to pin (over 40 megapixels)");
    return;
  }
  if (!f->found || (!f->text && !f->png)) {
    report(sel_offer ? "nothing to pin: no text, image or files on the "
                       "clipboard"
                     : "the clipboard is empty");
    return;
  }
  int same = find_same(f->kind, f->text, f->png);
  if (same >= 0) {
    char *m = g_strdup_printf("already pinned as r%d", same);
    report(m);
    g_free(m);
    return;
  }
  /* One retry: the first call may only reload outside changes. */
  if (!store_ready_for_change() && !store_ready_for_change()) {
    report("could not pin: the registers file has a problem");
    return;
  }
  Item *it = g_new0(Item, 1);
  it->kind = f->kind;
  it->secret = f->secret;
  it->text = g_strdup(f->text ? f->text : "");
  it->png = f->png ? g_bytes_ref(f->png) : NULL;
  it->w = f->w;
  it->h = f->h;
  if (f->secret) {
    GDateTime *now = g_date_time_new_now_local();
    it->label = g_date_time_format(now, "secret %Y-%m-%d %H:%M");
    g_date_time_unref(now);
  } else {
    it->label = g_strdup("");
  }
  g_ptr_array_add(items, it);
  gboolean ok = store_save();
  rebuild_list();
  char *m = ok ? g_strdup_printf("pinned as r%u", items->len - 1)
               : g_strdup("could not save the registers file");
  report(m);
  g_free(m);
  if (popup_visible())
    clipbar_show(f);
}

static void pin_fetched(Fetch *f) {
  pin_fetch(f);
  fetch_free(f);
}

static gboolean pin_gave_up(gpointer d) {
  (void)d;
  pin_timer = 0;
  if (pin_pending) {
    pin_pending = FALSE;
    report("could not read the clipboard: velloreg did not get the focus");
  }
  return G_SOURCE_REMOVE;
}

static void pin_clipboard(void) {
  if (!dc_device && !popup_visible()) {
    /* Only a focused window may read the clipboard here: open the popup and
     * pin as soon as it has looked. */
    pin_pending = TRUE;
    if (pin_timer)
      g_source_remove(pin_timer);
    pin_timer = g_timeout_add(2500, pin_gave_up, NULL);
    show_popup(PLACE_TRAY, 0, 0, FALSE);
    return;
  }
  if (cur && cur->serial == sel_serial && !cur->hidden && cur->found) {
    pin_fetch(cur);
    return;
  }
  fetch_start(TRUE, pin_fetched);
}

static void on_clipbar(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  pin_clipboard();
}

/* ---- Editor ---- */
static void on_secret_toggled(GtkToggleButton *t, gpointer d) {
  (void)d;
  if (edit_kind != KIND_TEXT)
    return; /* images and files only change their flag */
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

static void update_secret_label(void) {
  char *s = g_strdup_printf(
      "secret: hidden, kept out of clipboard history, cleared after %d s",
      cfg.secret_secs);
  gtk_button_set_label(GTK_BUTTON(ed_secret), s);
  gtk_label_set_line_wrap(GTK_LABEL(gtk_bin_get_child(GTK_BIN(ed_secret))),
                          TRUE);
  g_free(s);
}

static void editor_media(Item *it) {
  if (it->kind == KIND_IMAGE && !it->secret) {
    int sc = gtk_widget_get_scale_factor(win);
    GdkPixbuf *pb = png_thumb(it->png, (cfg.width - 40) * sc, 200 * sc);
    if (pb) {
      cairo_surface_t *cs = gdk_cairo_surface_create_from_pixbuf(pb, sc, NULL);
      gtk_image_set_from_surface(GTK_IMAGE(ed_media_img), cs);
      cairo_surface_destroy(cs);
      g_object_unref(pb);
    } else {
      gtk_image_set_from_icon_name(GTK_IMAGE(ed_media_img),
                                   "image-x-generic-symbolic",
                                   GTK_ICON_SIZE_DIALOG);
    }
  } else {
    gtk_image_set_from_icon_name(GTK_IMAGE(ed_media_img),
                                 it->secret ? "dialog-password-symbolic"
                                 : it->kind == KIND_FILES
                                     ? "folder-documents-symbolic"
                                     : "image-x-generic-symbolic",
                                 GTK_ICON_SIZE_DIALOG);
  }
  char *info;
  if (it->secret) {
    info = g_strdup("contents hidden (secret)");
  } else if (it->kind == KIND_IMAGE) {
    char *sz = size_text(g_bytes_get_size(it->png));
    info = g_strdup_printf("image · %d×%d · %s", it->w, it->h, sz);
    g_free(sz);
  } else {
    char *paths = uris_as(it->text, URIS_PATHS);
    char **v = g_strsplit(paths, "\n", -1);
    GString *s = g_string_new(NULL);
    guint n = g_strv_length(v);
    for (guint i = 0; i < n && i < 8; i++) {
      char *t = tilde(v[i]);
      g_string_append_printf(s, "%s%s", s->len ? "\n" : "", t);
      g_free(t);
    }
    if (n > 8)
      g_string_append_printf(s, "\n… and %u more", n - 8);
    info = g_string_free(s, FALSE);
    g_strfreev(v);
    g_free(paths);
  }
  gtk_label_set_text(GTK_LABEL(ed_media_lbl), info);
  g_free(info);
}

static void open_editor(int idx) {
  editing = idx;
  Item *it = (idx >= 0 && (guint)idx < items->len) ? items->pdata[idx] : NULL;
  clear_editor_fields();
  edit_orig_label = g_strdup(it ? it->label : "");
  edit_orig_secret = it ? it->secret : FALSE;
  edit_kind = it ? it->kind : KIND_TEXT;

  char *title = it ? g_strdup_printf("edit r%d", idx)
                   : g_strdup_printf("new register · r%u", items->len);
  gtk_label_set_text(GTK_LABEL(ed_title), title);
  g_free(title);
  gtk_entry_set_text(GTK_ENTRY(ed_name), it ? it->label : "");
  gboolean text_secret = it && it->kind == KIND_TEXT && it->secret;
  GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(ed_text));
  gtk_text_buffer_set_text(
      buf, it && it->kind == KIND_TEXT && !it->secret ? it->text : "", -1);
  gtk_entry_set_text(GTK_ENTRY(ed_pass), text_secret ? it->text : "");
  gtk_entry_set_visibility(GTK_ENTRY(ed_pass), FALSE);
  if (it && it->kind != KIND_TEXT) {
    edit_media_text = g_strdup(it->text);
    edit_media_png = it->png ? g_bytes_ref(it->png) : NULL;
    editor_media(it);
  }
  update_secret_label();
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ed_secret), it && it->secret);
  gtk_stack_set_visible_child_name(GTK_STACK(ed_content),
                                   edit_kind != KIND_TEXT ? "media"
                                   : text_secret          ? "pass"
                                                          : "text");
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
  gboolean media = edit_kind != KIND_TEXT;
  const char *name = gtk_entry_get_text(GTK_ENTRY(ed_name));
  char *content = NULL;
  if (media) {
    content = g_strdup(edit_media_text ? edit_media_text : "");
  } else if (secret) {
    content = g_strdup(gtk_entry_get_text(GTK_ENTRY(ed_pass)));
  } else {
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(ed_text));
    GtkTextIter a, z;
    gtk_text_buffer_get_bounds(buf, &a, &z);
    content = gtk_text_buffer_get_text(buf, &a, &z, FALSE);
  }
  const char *problem = NULL;
  if (!media && !content[0])
    problem = "the content is empty.";
  else if (secret && !name[0])
    problem = "give the secret register a name.";
  else if (store_broken)
    problem = "the registers file has a problem; nothing was saved.";
  if (problem) {
    gtk_label_set_text(GTK_LABEL(ed_error), problem);
    wipe_free(content);
    return;
  }

  /* Pick up outside edits first; if the register we were editing changed
   * underneath us, keep the user's version as a new register instead. */
  gboolean as_new = FALSE;
  if (reload_pending || disk_changed()) {
    store_reload();
    if (store_broken) {
      gtk_label_set_text(GTK_LABEL(ed_error),
                         "the registers file has a problem now; nothing was "
                         "saved.");
      wipe_free(content);
      return;
    }
    if (editing >= 0) {
      Item *c = (guint)editing < items->len ? items->pdata[editing] : NULL;
      if (!c || g_strcmp0(c->label, edit_orig_label) != 0 ||
          c->secret != edit_orig_secret || c->kind != edit_kind) {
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
    it->kind = edit_kind;
    if (media && edit_media_png) {
      it->png = g_bytes_ref(edit_media_png);
      png_size(it->png, &it->w, &it->h);
    }
    g_ptr_array_add(items, it);
  }
  it->label = g_strdup(name);
  it->text = content;
  it->secret = secret;
  gboolean ok = store_save();
  rebuild_list();
  close_editor();
  if (!ok)
    flash("could not save the registers file");
  else if (as_new)
    flash("original changed on disk: saved as new");
}

static void open_settings(const char *page);

static void on_gear(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  hide_popup();
  open_settings(NULL);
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
  /* Ctrl+P pins the clipboard; Ctrl+, opens the settings. */
  if (!editor_open() && (ev->state & GDK_CONTROL_MASK)) {
    if (ev->keyval == GDK_KEY_p) {
      pin_clipboard();
      return TRUE;
    }
    if (ev->keyval == GDK_KEY_comma) {
      on_gear(NULL, NULL);
      return TRUE;
    }
  }
  return FALSE;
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

/* The gear is drawn here, so it looks the same in every icon theme. */
static const char gear_svg[] =
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 16 16'>"
    "<circle cx='8' cy='8' r='4.1' fill='none' stroke='#f8f8f2' "
    "stroke-width='2'/><g fill='#f8f8f2'>"
    "<rect x='6.9' y='0.9' width='2.2' height='3' rx='0.5'/>"
    "<rect x='6.9' y='0.9' width='2.2' height='3' rx='0.5' "
    "transform='rotate(45 8 8)'/>"
    "<rect x='6.9' y='0.9' width='2.2' height='3' rx='0.5' "
    "transform='rotate(90 8 8)'/>"
    "<rect x='6.9' y='0.9' width='2.2' height='3' rx='0.5' "
    "transform='rotate(135 8 8)'/>"
    "<rect x='6.9' y='0.9' width='2.2' height='3' rx='0.5' "
    "transform='rotate(180 8 8)'/>"
    "<rect x='6.9' y='0.9' width='2.2' height='3' rx='0.5' "
    "transform='rotate(225 8 8)'/>"
    "<rect x='6.9' y='0.9' width='2.2' height='3' rx='0.5' "
    "transform='rotate(270 8 8)'/>"
    "<rect x='6.9' y='0.9' width='2.2' height='3' rx='0.5' "
    "transform='rotate(315 8 8)'/></g></svg>";

static GtkWidget *gear_button(void) {
  GtkWidget *b = flat_icon_button("emblem-system-symbolic", "settings (Ctrl+,)",
                                  G_CALLBACK(on_gear));
  int sc = gtk_widget_get_scale_factor(win);
  GdkPixbufLoader *l = gdk_pixbuf_loader_new_with_type("svg", NULL);
  if (!l)
    return b; /* no SVG loader: keep the theme's icon */
  gdk_pixbuf_loader_set_size(l, 16 * sc, 16 * sc);
  gboolean wrote = gdk_pixbuf_loader_write(l, (const guchar *)gear_svg,
                                           sizeof gear_svg - 1, NULL);
  gboolean closed = gdk_pixbuf_loader_close(l, NULL);
  GdkPixbuf *pb = wrote && closed ? gdk_pixbuf_loader_get_pixbuf(l) : NULL;
  if (pb) {
    cairo_surface_t *cs = gdk_cairo_surface_create_from_pixbuf(pb, sc, NULL);
    gtk_button_set_image(GTK_BUTTON(b), gtk_image_new_from_surface(cs));
    cairo_surface_destroy(cs);
  }
  g_object_unref(l);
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

  g_signal_connect(win, "size-allocate", G_CALLBACK(on_win_size), NULL);
  frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_style_context_add_class(gtk_widget_get_style_context(frame), "vr-frame");
  gtk_widget_set_size_request(frame, cfg.width, cfg.height);
  gtk_container_add(GTK_CONTAINER(win), frame);

  stack = gtk_stack_new();
  gtk_stack_set_transition_type(GTK_STACK(stack),
                                GTK_STACK_TRANSITION_TYPE_CROSSFADE);
  gtk_box_pack_start(GTK_BOX(frame), stack, TRUE, TRUE, 0);

  /* Page: list */
  GtkWidget *lp = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
  search = gtk_search_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(search), "search registers…");
  gtk_box_pack_start(GTK_BOX(hdr), search, TRUE, TRUE, 0);
  gtk_box_pack_start(GTK_BOX(hdr),
                     flat_icon_button("list-add-symbolic",
                                      "store a new register",
                                      G_CALLBACK(on_add)),
                     FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(hdr), gear_button(), FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(lp), hdr, FALSE, FALSE, 0);

  /* What is on the clipboard now, one click from becoming a register. */
  clipbar = gtk_button_new();
  gtk_button_set_relief(GTK_BUTTON(clipbar), GTK_RELIEF_NONE);
  gtk_widget_set_can_focus(clipbar, FALSE);
  gtk_style_context_add_class(gtk_widget_get_style_context(clipbar), "clipbar");
  GtkWidget *cb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  clip_icon = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_valign(clip_icon, GTK_ALIGN_CENTER);
  gtk_box_pack_start(GTK_BOX(cb), clip_icon, FALSE, FALSE, 0);
  GtkWidget *cv = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_valign(cv, GTK_ALIGN_CENTER);
  gtk_box_pack_start(GTK_BOX(cv), small_label("clipboard", "cliptag"), FALSE,
                     FALSE, 0);
  clip_prev = fit_label(small_label("", "preview"));
  gtk_box_pack_start(GTK_BOX(cv), clip_prev, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(cb), cv, TRUE, TRUE, 0);
  clip_hint = small_label("pin", "pin");
  gtk_widget_set_valign(clip_hint, GTK_ALIGN_CENTER);
  gtk_box_pack_end(GTK_BOX(cb), clip_hint, FALSE, FALSE, 0);
  gtk_container_add(GTK_CONTAINER(clipbar), cb);
  gtk_widget_show_all(cb);
  g_signal_connect(clipbar, "clicked", G_CALLBACK(on_clipbar), NULL);
  gtk_box_pack_start(GTK_BOX(lp), clipbar, FALSE, FALSE, 0);
  gtk_widget_set_no_show_all(clipbar, TRUE);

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
  ed_title = fit_label(gtk_label_new(""));
  gtk_label_set_xalign(GTK_LABEL(ed_title), 0);
  gtk_label_set_ellipsize(GTK_LABEL(ed_title), PANGO_ELLIPSIZE_END);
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
  GtkWidget *mbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  gtk_style_context_add_class(gtk_widget_get_style_context(mbox), "editbox");
  ed_media_img = gtk_image_new();
  gtk_box_pack_start(GTK_BOX(mbox), ed_media_img, TRUE, TRUE, 0);
  ed_media_lbl = fit_label(gtk_label_new(""));
  gtk_label_set_line_wrap(GTK_LABEL(ed_media_lbl), TRUE);
  gtk_label_set_line_wrap_mode(GTK_LABEL(ed_media_lbl), PANGO_WRAP_WORD_CHAR);
  gtk_style_context_add_class(gtk_widget_get_style_context(ed_media_lbl),
                              "media");
  gtk_box_pack_start(GTK_BOX(mbox), ed_media_lbl, FALSE, FALSE, 0);
  gtk_stack_add_named(GTK_STACK(ed_content), mbox, "media");
  gtk_box_pack_start(GTK_BOX(ep), ed_content, TRUE, TRUE, 0);

  ed_secret = gtk_check_button_new_with_label("secret");
  update_secret_label();
  g_signal_connect(ed_secret, "toggled", G_CALLBACK(on_secret_toggled), NULL);
  gtk_box_pack_start(GTK_BOX(ep), ed_secret, FALSE, FALSE, 0);

  ed_error = fit_label(gtk_label_new(""));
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
  brand_lbl = gtk_label_new(NULL);
  update_brand();
  gtk_box_pack_start(GTK_BOX(foot), brand_lbl, FALSE, FALSE, 0);
  status_lbl = fit_label(gtk_label_new(""));
  gtk_label_set_ellipsize(GTK_LABEL(status_lbl), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign(GTK_LABEL(status_lbl), 1);
  gtk_box_pack_end(GTK_BOX(foot), status_lbl, TRUE, TRUE, 0);
  gtk_box_pack_end(GTK_BOX(frame), foot, FALSE, FALSE, 0);

  g_signal_connect(win, "draw", G_CALLBACK(on_draw), NULL);
  g_signal_connect(win, "map-event", G_CALLBACK(on_map), NULL);
  g_signal_connect(win, "unmap-event", G_CALLBACK(on_unmap), NULL);
  g_signal_connect(win, "focus-out-event", G_CALLBACK(on_focus_out), NULL);
  g_signal_connect(win, "focus-in-event", G_CALLBACK(on_focus_in), NULL);
  g_signal_connect(win, "key-press-event", G_CALLBACK(on_key), NULL);
  g_signal_connect(win, "delete-event", G_CALLBACK(gtk_widget_hide_on_delete),
                   NULL);

  gtk_widget_show_all(frame);
  gtk_widget_realize(win);
}

/* ---- Global shortcuts (KDE kglobalaccel) ----
 * Registered like any KDE app's, so they also show up (and can be changed)
 * in System Settings > Keyboard > Shortcuts. Keys are Qt key codes. */
#define QT_SHIFT 0x02000000
#define QT_CTRL 0x04000000
#define QT_ALT 0x08000000
#define QT_META 0x10000000
#define QT_MODS (QT_SHIFT | QT_CTRL | QT_ALT | QT_META)
#define QT_F1 0x01000030
#define KGA_IS_DEFAULT 1u
#define KGA_SET_PRESENT 2u
#define KGA_NO_AUTOLOAD 4u

typedef struct {
  const char *id, *friendly;
  int def, cur;
  GtkWidget *btn;
} Action;

enum { ACT_TRAY, ACT_POINTER, ACT_PIN, N_ACTIONS };
static Action actions[N_ACTIONS] = {
    {"open-tray", "Open velloreg next to the tray", QT_META | QT_CTRL | 'V', 0,
     NULL},
    {"open-pointer", "Open velloreg at the mouse pointer",
     QT_META | QT_ALT | 'V', 0, NULL},
    {"pin-clipboard", "Pin the clipboard to velloreg", 0, 0, NULL},
};
static gboolean kga_ok;
static int recording = -1; /* action whose keys are being recorded */

/* Shortcuts through the desktop portal (see portal_start) */
static gboolean portal_ok;              /* our shortcuts are bound */
static guint32 portal_version;          /* 2+: can open its settings */
static char *portal_trigger[N_ACTIONS]; /* as the desktop describes it */
static const char *portal_note;         /* why there are no shortcuts */

static char *portal_text(int a) {
  return g_strdup(portal_trigger[a] && *portal_trigger[a] ? portal_trigger[a]
                                                          : "not set");
}

static GVariant *action_id(int a) {
  const char *v[] = {APP_NAME, actions[a].id, APP_NAME, actions[a].friendly};
  return g_variant_new_strv(v, 4);
}

static GVariant *keys_v(int k) {
  gint32 x = k;
  return g_variant_new_fixed_array(G_VARIANT_TYPE_INT32, &x, k ? 1 : 0,
                                   sizeof x);
}

static GVariant *kga_call(const char *method, GVariant *params,
                          const char *reply) {
  GError *e = NULL;
  GVariant *r = g_dbus_connection_call_sync(
      bus, "org.kde.kglobalaccel", "/kglobalaccel", "org.kde.KGlobalAccel",
      method, params, reply ? G_VARIANT_TYPE(reply) : NULL,
      G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &e);
  if (!r) {
    g_message("velloreg: kglobalaccel %s: %s", method, e->message);
    g_error_free(e);
  }
  return r;
}

/* (ai) -> its first key, or 0. */
static int first_key(GVariant *r) {
  GVariant *a = g_variant_get_child_value(r, 0);
  gsize n = 0;
  const gint32 *v = g_variant_get_fixed_array(a, &n, sizeof(gint32));
  int k = n ? v[0] : 0;
  g_variant_unref(a);
  return k;
}

static char *shortcut_text(int k) {
  if (!k)
    return g_strdup("not set");
  static const struct {
    int key;
    const char *name;
  } names[] = {
      {0x20, "Space"},           {0x01000000, "Esc"},    {0x01000001, "Tab"},
      {0x01000003, "Backspace"}, {0x01000004, "Return"}, {0x01000005, "Enter"},
      {0x01000006, "Ins"},       {0x01000007, "Del"},    {0x01000008, "Pause"},
      {0x01000009, "Print"},     {0x01000010, "Home"},   {0x01000011, "End"},
      {0x01000012, "Left"},      {0x01000013, "Up"},     {0x01000014, "Right"},
      {0x01000015, "Down"},      {0x01000016, "PgUp"},   {0x01000017, "PgDown"},
      {0x01000055, "Menu"}};
  GString *s = g_string_new(NULL);
  if (k & QT_META)
    g_string_append(s, "Meta+");
  if (k & QT_CTRL)
    g_string_append(s, "Ctrl+");
  if (k & QT_ALT)
    g_string_append(s, "Alt+");
  if (k & QT_SHIFT)
    g_string_append(s, "Shift+");
  int key = k & ~QT_MODS;
  const char *name = NULL;
  for (size_t i = 0; i < G_N_ELEMENTS(names) && !name; i++)
    if (names[i].key == key)
      name = names[i].name;
  if (name)
    g_string_append(s, name);
  else if (key >= QT_F1 && key < QT_F1 + 35)
    g_string_append_printf(s, "F%d", key - QT_F1 + 1);
  else if (key > 0x20 && key < 0x7f)
    g_string_append_c(s, (char)key);
  else
    g_string_append_printf(s, "0x%x", key);
  return g_string_free(s, FALSE);
}

static const struct {
  guint gdk;
  int qt;
} qt_map[] = {{GDK_KEY_Tab, 0x01000001},       {GDK_KEY_Return, 0x01000004},
              {GDK_KEY_KP_Enter, 0x01000005},  {GDK_KEY_Insert, 0x01000006},
              {GDK_KEY_Pause, 0x01000008},     {GDK_KEY_Print, 0x01000009},
              {GDK_KEY_Home, 0x01000010},      {GDK_KEY_End, 0x01000011},
              {GDK_KEY_Left, 0x01000012},      {GDK_KEY_Up, 0x01000013},
              {GDK_KEY_Right, 0x01000014},     {GDK_KEY_Down, 0x01000015},
              {GDK_KEY_Page_Up, 0x01000016},   {GDK_KEY_Page_Down, 0x01000017},
              {GDK_KEY_Menu, 0x01000055},      {GDK_KEY_Delete, 0x01000007},
              {GDK_KEY_BackSpace, 0x01000003}, {GDK_KEY_Escape, 0x01000000}};

/* GDK keyval (as typed without Shift) -> Qt key, or 0. */
static int qt_key(guint kv) {
  if (kv >= 'a' && kv <= 'z')
    return (int)(kv - 'a' + 'A');
  if (kv >= 0x20 && kv < 0x7f)
    return (int)kv;
  if (kv >= GDK_KEY_F1 && kv <= GDK_KEY_F35)
    return QT_F1 + (int)(kv - GDK_KEY_F1);
  for (size_t i = 0; i < G_N_ELEMENTS(qt_map); i++)
    if (qt_map[i].gdk == kv && kv != GDK_KEY_Escape)
      return qt_map[i].qt;
  return 0;
}

/* Qt key with modifiers -> a trigger as the XDG shortcuts spec writes it
 * ("LOGO+CTRL+v"), or NULL. */
static char *xdg_trigger(int k) {
  int key = k & ~QT_MODS;
  guint kv = 0;
  if (key > 0x20 && key < 0x7f)
    kv = (guint)g_ascii_tolower((char)key);
  else if (key == 0x20)
    kv = GDK_KEY_space;
  else if (key >= QT_F1 && key < QT_F1 + 35)
    kv = GDK_KEY_F1 + (guint)(key - QT_F1);
  for (size_t i = 0; i < G_N_ELEMENTS(qt_map) && !kv; i++)
    if (qt_map[i].qt == key)
      kv = qt_map[i].gdk;
  const char *name = kv ? gdk_keyval_name(kv) : NULL;
  if (!name)
    return NULL;
  return g_strdup_printf("%s%s%s%s%s", k & QT_CTRL ? "CTRL+" : "",
                         k & QT_ALT ? "ALT+" : "", k & QT_SHIFT ? "SHIFT+" : "",
                         k & QT_META ? "LOGO+" : "", name);
}

static void shortcut_labels(void) {
  for (int a = 0; a < N_ACTIONS; a++) {
    if (!actions[a].btn)
      continue;
    GtkStyleContext *sc = gtk_widget_get_style_context(actions[a].btn);
    if (a == recording) {
      gtk_button_set_label(GTK_BUTTON(actions[a].btn), "press keys…");
      gtk_style_context_add_class(sc, "recording");
    } else {
      char *t = kga_ok ? shortcut_text(actions[a].cur) : portal_text(a);
      gtk_button_set_label(GTK_BUTTON(actions[a].btn), t);
      gtk_style_context_remove_class(sc, "recording");
      g_free(t);
    }
  }
}

/* Who already uses key k, for the error message. */
static char *shortcut_owner(int k) {
  GVariant *r =
      kga_call("getGlobalShortcutsByKey", g_variant_new("(i)", k), NULL);
  char *who = NULL;
  if (r) {
    GVariant *arr = g_variant_get_child_value(r, 0);
    if (g_variant_n_children(arr) > 0) {
      GVariant *e = g_variant_get_child_value(arr, 0);
      const char *comp = NULL, *name = NULL;
      g_variant_get_child(e, 3, "&s", &comp);
      g_variant_get_child(e, 1, "&s", &name);
      who = g_strdup_printf("%s: %s", comp, name);
      g_variant_unref(e);
    }
    g_variant_unref(arr);
    g_variant_unref(r);
  }
  return who ? who : g_strdup("another shortcut");
}

/* Sets action a to key k (0 clears it). */
static gboolean shortcut_set(int a, int k, char **why) {
  if (!kga_ok) {
    *why = g_strdup("KDE's global shortcut service is not available");
    return FALSE;
  }
  if (k) {
    for (int b = 0; b < N_ACTIONS; b++) /* moving a key between our actions */
      if (b != a && actions[b].cur == k) {
        GVariant *r =
            kga_call("setShortcut",
                     g_variant_new("(@as@aiu)", action_id(b), keys_v(0),
                                   KGA_SET_PRESENT | KGA_NO_AUTOLOAD),
                     "(ai)");
        if (r) {
          actions[b].cur = first_key(r);
          g_variant_unref(r);
        }
      }
    gboolean free_key = TRUE;
    GVariant *r = kga_call("isGlobalShortcutAvailable",
                           g_variant_new("(is)", k, APP_NAME), "(b)");
    if (r) {
      g_variant_get(r, "(b)", &free_key);
      g_variant_unref(r);
    }
    if (!free_key) {
      char *t = shortcut_text(k), *who = shortcut_owner(k);
      *why = g_strdup_printf("%s is taken by %s", t, who);
      g_free(t);
      g_free(who);
      return FALSE;
    }
  }
  GVariant *r = kga_call("setShortcut",
                         g_variant_new("(@as@aiu)", action_id(a), keys_v(k),
                                       KGA_SET_PRESENT | KGA_NO_AUTOLOAD),
                         "(ai)");
  if (!r) {
    *why = g_strdup("KDE did not answer");
    return FALSE;
  }
  actions[a].cur = first_key(r);
  g_variant_unref(r);
  if (actions[a].cur != k) {
    char *t = shortcut_text(k);
    *why = g_strdup_printf("KDE refused %s", t);
    g_free(t);
    return FALSE;
  }
  return TRUE;
}

static void on_kga_pressed(GDBusConnection *c, const gchar *sender,
                           const gchar *path, const gchar *iface,
                           const gchar *sig, GVariant *p, gpointer d) {
  (void)c;
  (void)sender;
  (void)path;
  (void)iface;
  (void)sig;
  (void)d;
  const char *comp = NULL, *act = NULL;
  gint64 ts = 0;
  g_variant_get(p, "(&s&sx)", &comp, &act, &ts);
  if (g_strcmp0(comp, APP_NAME) != 0)
    return;
  if (g_str_equal(act, actions[ACT_TRAY].id))
    toggle_popup(PLACE_TRAY, 0, 0, FALSE);
  else if (g_str_equal(act, actions[ACT_POINTER].id))
    toggle_at_pointer();
  else if (g_str_equal(act, actions[ACT_PIN].id))
    pin_clipboard();
}

/* Changed in System Settings: keep our buttons in step. */
static void on_kga_changed(GDBusConnection *c, const gchar *sender,
                           const gchar *path, const gchar *iface,
                           const gchar *sig, GVariant *p, gpointer d) {
  (void)c;
  (void)sender;
  (void)path;
  (void)iface;
  (void)d;
  GVariant *idv = g_variant_get_child_value(p, 0);
  gsize n = 0;
  const char **id = g_variant_get_strv(idv, &n);
  int k = 0;
  if (g_str_equal(sig, "yourShortcutGotChanged")) {
    GVariant *kv = g_variant_get_child_value(p, 1);
    gsize m = 0;
    const gint32 *v = g_variant_get_fixed_array(kv, &m, sizeof(gint32));
    k = m ? v[0] : 0;
    g_variant_unref(kv);
  } else { /* yourShortcutsChanged: a(ai) */
    GVariant *kv = g_variant_get_child_value(p, 1);
    if (g_variant_n_children(kv) > 0) {
      GVariant *seq = g_variant_get_child_value(kv, 0);
      k = first_key(seq);
      g_variant_unref(seq);
    }
    g_variant_unref(kv);
  }
  if (n >= 2 && g_str_equal(id[0], APP_NAME))
    for (int a = 0; a < N_ACTIONS; a++)
      if (g_str_equal(id[1], actions[a].id))
        actions[a].cur = k;
  g_free(id);
  g_variant_unref(idv);
  shortcut_labels();
}

static void shortcuts_start(void) {
  for (int a = 0; a < N_ACTIONS; a++) {
    GVariant *r =
        kga_call("doRegister", g_variant_new("(@as)", action_id(a)), NULL);
    if (!r)
      return;
    g_variant_unref(r);
    r = kga_call("setShortcut",
                 g_variant_new("(@as@aiu)", action_id(a),
                               keys_v(actions[a].def), KGA_IS_DEFAULT),
                 "(ai)");
    if (r)
      g_variant_unref(r);
    /* Present; keeps whatever the user chose before (or the default). */
    r = kga_call("setShortcut",
                 g_variant_new("(@as@aiu)", action_id(a),
                               keys_v(actions[a].def), KGA_SET_PRESENT),
                 "(ai)");
    if (r) {
      actions[a].cur = first_key(r);
      g_variant_unref(r);
    }
  }
  kga_ok = TRUE;
  GVariant *r = kga_call("getComponent", g_variant_new("(s)", APP_NAME), "(o)");
  if (r) {
    const char *path = NULL;
    g_variant_get(r, "(&o)", &path);
    g_dbus_connection_signal_subscribe(
        bus, "org.kde.kglobalaccel", "org.kde.kglobalaccel.Component",
        "globalShortcutPressed", path, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        on_kga_pressed, NULL, NULL);
    g_variant_unref(r);
  }
  g_dbus_connection_signal_subscribe(
      bus, "org.kde.kglobalaccel", "org.kde.KGlobalAccel",
      "yourShortcutGotChanged", "/kglobalaccel", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
      on_kga_changed, NULL, NULL);
  g_dbus_connection_signal_subscribe(
      bus, "org.kde.kglobalaccel", "org.kde.KGlobalAccel",
      "yourShortcutsChanged", "/kglobalaccel", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
      on_kga_changed, NULL, NULL);
}

static void block_shortcuts(gboolean on) {
  GVariant *r =
      kga_call("blockGlobalShortcuts", g_variant_new("(b)", on), NULL);
  if (r)
    g_variant_unref(r);
}

static void shortcuts_stop(void) {
  if (!kga_ok)
    return;
  if (recording >= 0)
    block_shortcuts(FALSE);
  for (int a = 0; a < N_ACTIONS; a++) {
    GVariant *r =
        kga_call("setInactive", g_variant_new("(@as)", action_id(a)), NULL);
    if (r)
      g_variant_unref(r);
  }
}

/* ---- Global shortcuts (XDG desktop portal: GNOME and others) ----
 * Without kglobalaccel, shortcuts go through the GlobalShortcuts portal: the
 * desktop asks the user once to confirm the keys, then keeps them. A private
 * connection lets us tell the portal our app ID before GTK talks to it. */
#define PORTAL_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define PORTAL_GS "org.freedesktop.portal.GlobalShortcuts"

static GDBusConnection *portal_bus;
static char *portal_session;
static guint portal_lock_timer;
static void sc_status(void);

/* main() makes us non-dumpable, which also hides /proc/<pid>/root; the
 * portal reads it once per connection to tell a host app from a sandboxed
 * one, then remembers the answer. So we stay dumpable only until the
 * portal has seen us (at most a few seconds, at startup). */
static void portal_lock(void) {
  prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
  if (portal_lock_timer) {
    g_source_remove(portal_lock_timer);
    portal_lock_timer = 0;
  }
}

static gboolean portal_lock_due(gpointer d) {
  (void)d;
  portal_lock_timer = 0;
  portal_lock();
  return G_SOURCE_REMOVE;
}

typedef void (*PortalDone)(guint32 code, GVariant *res);
typedef struct {
  guint sub;
  PortalDone done;
} PortalReq;

static void portal_response(GDBusConnection *c, const gchar *sender,
                            const gchar *path, const gchar *iface,
                            const gchar *sig, GVariant *p, gpointer d) {
  (void)sender;
  (void)path;
  (void)iface;
  (void)sig;
  PortalReq *r = d;
  guint32 code = 2;
  GVariant *res = NULL;
  g_variant_get(p, "(u@a{sv})", &code, &res);
  g_dbus_connection_signal_unsubscribe(c, r->sub);
  r->done(code, res);
  g_variant_unref(res);
  g_free(r);
}

static void portal_sent(GObject *src, GAsyncResult *res, gpointer d) {
  GError *e = NULL;
  GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
  if (v) { /* the answer comes later, as a Response signal */
    g_variant_unref(v);
    return;
  }
  PortalReq *r = d;
  g_message("velloreg: shortcuts portal: %s", e->message);
  g_error_free(e);
  g_dbus_connection_signal_unsubscribe(portal_bus, r->sub);
  r->done(2, NULL);
  g_free(r);
}

/* One request; its options dict must carry handle_token = token. */
static void portal_request(const char *method, GVariant *params,
                           const char *token, PortalDone done) {
  char *sender = g_strdup(g_dbus_connection_get_unique_name(portal_bus) + 1);
  for (char *s = sender; *s; s++)
    if (*s == '.')
      *s = '_';
  char *path = g_strdup_printf(PORTAL_PATH "/request/%s/%s", sender, token);
  PortalReq *r = g_new0(PortalReq, 1);
  r->done = done;
  r->sub = g_dbus_connection_signal_subscribe(
      portal_bus, PORTAL_NAME, "org.freedesktop.portal.Request", "Response",
      path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, portal_response, r, NULL);
  g_dbus_connection_call(portal_bus, PORTAL_NAME, PORTAL_PATH, PORTAL_GS,
                         method, params, G_VARIANT_TYPE("(o)"),
                         G_DBUS_CALL_FLAGS_NONE, -1, NULL, portal_sent, r);
  g_free(path);
  g_free(sender);
}

static char *portal_token(void) {
  static guint n;
  return g_strdup_printf("velloreg%u", ++n);
}

/* "Press <Control><Super>v" (GNOME) -> "Ctrl+Super+V". Anything else is
 * shown as the desktop wrote it. */
static char *pretty_trigger(const char *t) {
  if (!t)
    return NULL;
  if (g_str_has_prefix(t, "Press "))
    t += 6;
  if (*t != '<')
    return g_strdup(t);
  static const struct {
    const char *from, *to;
  } mods[] = {{"<Control>", "Ctrl+"}, {"<Primary>", "Ctrl+"},
              {"<Super>", "Super+"},  {"<Alt>", "Alt+"},
              {"<Shift>", "Shift+"},  {"<Meta>", "Meta+"}};
  GString *s = g_string_new(NULL);
  while (*t == '<') {
    gboolean known = FALSE;
    for (size_t i = 0; i < G_N_ELEMENTS(mods) && !known; i++)
      if (g_str_has_prefix(t, mods[i].from)) {
        g_string_append(s, mods[i].to);
        t += strlen(mods[i].from);
        known = TRUE;
      }
    if (!known)
      break;
  }
  if (t[0] && !t[1])
    g_string_append_c(s, g_ascii_toupper(t[0]));
  else
    g_string_append(s, t);
  return g_string_free(s, FALSE);
}

static void portal_read(GVariant *list) {
  GVariantIter it;
  const char *id = NULL;
  GVariant *props = NULL;
  g_variant_iter_init(&it, list);
  while (g_variant_iter_next(&it, "(&s@a{sv})", &id, &props)) {
    for (int a = 0; a < N_ACTIONS; a++)
      if (g_str_equal(id, actions[a].id)) {
        g_free(portal_trigger[a]);
        portal_trigger[a] = NULL;
        const char *t = NULL;
        if (g_variant_lookup(props, "trigger_description", "&s", &t))
          portal_trigger[a] = pretty_trigger(t);
      }
    g_variant_unref(props);
  }
  shortcut_labels();
}

static void portal_bound(guint32 code, GVariant *res) {
  GVariant *list = res ? g_variant_lookup_value(res, "shortcuts",
                                                G_VARIANT_TYPE("a(sa{sv})"))
                       : NULL;
  /* GNOME answers "failed" when one shortcut was left without keys, yet
   * binds the others: what it lists is what counts. */
  if (!list || g_variant_n_children(list) == 0) {
    portal_note = code == 1 ? "the shortcuts were not confirmed"
                            : "the desktop refused the shortcuts";
    g_message("velloreg: %s (answer %u)", portal_note, code);
  } else {
    portal_ok = TRUE;
    portal_note = NULL;
    portal_read(list);
    g_message("velloreg: shortcuts bound through the desktop portal");
  }
  if (list)
    g_variant_unref(list);
  sc_status();
}

static void portal_bind(void) {
  GVariantBuilder sc;
  g_variant_builder_init(&sc, G_VARIANT_TYPE("a(sa{sv})"));
  for (int a = 0; a < N_ACTIONS; a++) {
    if (a == ACT_POINTER) /* only KWin tells us where the pointer is */
      continue;
    GVariantBuilder o;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&o, "{sv}", "description",
                          g_variant_new_string(a == ACT_TRAY
                                                   ? "Open velloreg"
                                                   : actions[a].friendly));
    char *t = actions[a].def ? xdg_trigger(actions[a].def) : NULL;
    if (t)
      g_variant_builder_add(&o, "{sv}", "preferred_trigger",
                            g_variant_new_take_string(t));
    g_variant_builder_add(&sc, "(s@a{sv})", actions[a].id,
                          g_variant_builder_end(&o));
  }
  char *tok = portal_token();
  GVariantBuilder opt;
  g_variant_builder_init(&opt, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&opt, "{sv}", "handle_token",
                        g_variant_new_string(tok));
  portal_request("BindShortcuts",
                 g_variant_new("(o@a(sa{sv})s@a{sv})", portal_session,
                               g_variant_builder_end(&sc), "",
                               g_variant_builder_end(&opt)),
                 tok, portal_bound);
  g_free(tok);
}

static void portal_session_made(guint32 code, GVariant *res) {
  portal_lock(); /* the portal knows who we are by now */
  GVariant *h = res && code == 0
                    ? g_variant_lookup_value(res, "session_handle", NULL)
                    : NULL;
  if (h && (g_variant_is_of_type(h, G_VARIANT_TYPE_STRING) ||
            g_variant_is_of_type(h, G_VARIANT_TYPE_OBJECT_PATH)))
    portal_session = g_variant_dup_string(h, NULL);
  if (h)
    g_variant_unref(h);
  if (!portal_session) {
    portal_note = "the desktop's shortcut service did not answer";
    g_message("velloreg: %s", portal_note);
    sc_status();
    return;
  }
  portal_bind();
}

static void on_portal_signal(GDBusConnection *c, const gchar *sender,
                             const gchar *path, const gchar *iface,
                             const gchar *sig, GVariant *p, gpointer d) {
  (void)c;
  (void)sender;
  (void)path;
  (void)iface;
  (void)d;
  if (g_str_equal(sig, "ShortcutsChanged") &&
      g_variant_is_of_type(p, G_VARIANT_TYPE("(oa(sa{sv}))"))) {
    const char *session = NULL;
    GVariant *list = NULL;
    g_variant_get(p, "(&o@a(sa{sv}))", &session, &list);
    if (g_strcmp0(session, portal_session) == 0)
      portal_read(list);
    g_variant_unref(list);
    return;
  }
  if (!g_str_equal(sig, "Activated") ||
      !g_variant_is_of_type(p, G_VARIANT_TYPE("(osta{sv})")))
    return;
  const char *session = NULL, *id = NULL;
  guint64 ts = 0;
  GVariant *opts = NULL;
  g_variant_get(p, "(&o&st@a{sv})", &session, &id, &ts, &opts);
  if (g_strcmp0(session, portal_session) == 0) {
    const char *tok = NULL;
    g_clear_pointer(&activation_token, g_free);
    if (g_variant_lookup(opts, "activation_token", "&s", &tok) && *tok)
      activation_token = g_strdup(tok);
    if (g_str_equal(id, actions[ACT_TRAY].id))
      toggle_popup(PLACE_CENTER, 0, 0, FALSE);
    else if (g_str_equal(id, actions[ACT_PIN].id))
      pin_clipboard();
    g_clear_pointer(&activation_token, g_free); /* unused if nothing opened */
  }
  g_variant_unref(opts);
}

static void portal_start(void) {
  GError *e = NULL;
  prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
  portal_lock_timer = g_timeout_add_seconds(5, portal_lock_due, NULL);
  char *addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, &e);
  if (addr)
    portal_bus = g_dbus_connection_new_for_address_sync(
        addr,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
            G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, NULL, &e);
  g_free(addr);
  if (!portal_bus) {
    g_message("velloreg: session bus: %s", e->message);
    g_error_free(e);
    portal_note = "no session bus";
    portal_lock();
    return;
  }
  /* Our app ID, first thing on this connection. Older portals lack this
   * call; they guess the ID or go without. */
  GVariant *r = g_dbus_connection_call_sync(
      portal_bus, PORTAL_NAME, PORTAL_PATH,
      "org.freedesktop.host.portal.Registry", "Register",
      g_variant_new("(sa{sv})", APP_ID, NULL), NULL, G_DBUS_CALL_FLAGS_NONE,
      3000, NULL, NULL);
  if (r)
    g_variant_unref(r);
  r = g_dbus_connection_call_sync(
      portal_bus, PORTAL_NAME, PORTAL_PATH, "org.freedesktop.DBus.Properties",
      "Get", g_variant_new("(ss)", PORTAL_GS, "version"), G_VARIANT_TYPE("(v)"),
      G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
  if (r) {
    GVariant *v = NULL;
    g_variant_get(r, "(v)", &v);
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32))
      portal_version = g_variant_get_uint32(v);
    g_variant_unref(v);
    g_variant_unref(r);
  }
  if (!portal_version) {
    portal_note = "this desktop has no global shortcut service";
    g_message("velloreg: %s", portal_note);
    portal_lock();
    return;
  }
  g_dbus_connection_signal_subscribe(
      portal_bus, PORTAL_NAME, PORTAL_GS, NULL, PORTAL_PATH, NULL,
      G_DBUS_SIGNAL_FLAGS_NONE, on_portal_signal, NULL, NULL);
  char *tok = portal_token(), *stok = portal_token();
  GVariantBuilder opt;
  g_variant_builder_init(&opt, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&opt, "{sv}", "handle_token",
                        g_variant_new_string(tok));
  g_variant_builder_add(&opt, "{sv}", "session_handle_token",
                        g_variant_new_string(stok));
  portal_request("CreateSession",
                 g_variant_new("(@a{sv})", g_variant_builder_end(&opt)), tok,
                 portal_session_made);
  g_free(tok);
  g_free(stok);
}

/* Version 2 portals can show their own window to change the keys. */
static gboolean portal_configure(void) {
  if (!portal_ok || portal_version < 2 || !portal_session)
    return FALSE;
  g_dbus_connection_call(portal_bus, PORTAL_NAME, PORTAL_PATH, PORTAL_GS,
                         "ConfigureShortcuts",
                         g_variant_new("(osa{sv})", portal_session, "", NULL),
                         NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
  return TRUE;
}

/* ---- Notifications ---- */
static void notify(const char *body) {
  if (!bus)
    return;
  GVariantBuilder hints;
  g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&hints, "{sv}", "transient",
                        g_variant_new_boolean(TRUE));
  g_dbus_connection_call(
      bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
      "org.freedesktop.Notifications", "Notify",
      g_variant_new("(susss@as@a{sv}i)", APP_NAME, 0u, APP_NAME, APP_NAME, body,
                    g_variant_new_strv(NULL, 0), g_variant_builder_end(&hints),
                    2500),
      NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

/* ---- Tray icon (StatusNotifierItem) ---- */
#define MENU_PATH "/MenuBar" /* its menu, outside KDE (see menu_xml) */
static const char sni_xml[] =
    "<node><interface name='org.kde.StatusNotifierItem'>"
    "<property name='Category' type='s' access='read'/>"
    "<property name='Id' type='s' access='read'/>"
    "<property name='Title' type='s' access='read'/>"
    "<property name='Status' type='s' access='read'/>"
    "<property name='WindowId' type='i' access='read'/>"
    "<property name='IconName' type='s' access='read'/>"
    "<property name='IconPixmap' type='a(iiay)' access='read'/>"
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
static GVariant *icon_pixmap; /* a(iiay) for an icon file, or NULL */
static char *icon_shown;      /* cfg.tray_icon as currently shown */

static gboolean icon_is_file(const char *s) {
  return s[0] == '/' || s[0] == '~';
}

/* GdkPixbuf (RGBA) -> SNI pixmap (ARGB32, network byte order). */
static GVariant *pixmap_entry(GdkPixbuf *pb) {
  GdkPixbuf *rgba = gdk_pixbuf_add_alpha(pb, FALSE, 0, 0, 0);
  int w = gdk_pixbuf_get_width(rgba), h = gdk_pixbuf_get_height(rgba);
  int rs = gdk_pixbuf_get_rowstride(rgba);
  const guchar *px = gdk_pixbuf_read_pixels(rgba);
  gsize n = (gsize)w * (gsize)h * 4;
  guchar *out = g_malloc(n);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      const guchar *s = px + y * rs + x * 4;
      guchar *o = out + ((gsize)y * (gsize)w + (gsize)x) * 4;
      o[0] = s[3];
      o[1] = s[0];
      o[2] = s[1];
      o[3] = s[2];
    }
  g_object_unref(rgba);
  GVariant *data =
      g_variant_new_from_data(G_VARIANT_TYPE("ay"), out, n, TRUE, g_free, out);
  return g_variant_new("(ii@ay)", w, h, data);
}

static void tray_icon_load(void) {
  g_clear_pointer(&icon_pixmap, g_variant_unref);
  g_free(icon_shown);
  icon_shown = g_strdup(cfg.tray_icon);
  if (!icon_is_file(cfg.tray_icon))
    return;
  char *p = expand_path(cfg.tray_icon);
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiay)"));
  gboolean any = FALSE;
  static const int sizes[] = {22, 32, 48, 64};
  for (size_t i = 0; p && i < G_N_ELEMENTS(sizes); i++) {
    GdkPixbuf *pb =
        gdk_pixbuf_new_from_file_at_size(p, sizes[i], sizes[i], NULL);
    if (!pb)
      continue;
    g_variant_builder_add_value(&b, pixmap_entry(pb));
    g_object_unref(pb);
    any = TRUE;
  }
  GVariant *v = g_variant_ref_sink(g_variant_builder_end(&b));
  if (any)
    icon_pixmap = v;
  else {
    g_variant_unref(v);
    g_warning("velloreg: could not load the tray icon %s", cfg.tray_icon);
  }
  g_free(p);
}

static const char *tray_icon_name(void) {
  if (icon_is_file(cfg.tray_icon))
    return icon_pixmap ? "" : "velloreg-tray";
  return cfg.tray_icon;
}

static void tray_icon_update(void) {
  if (!bus || !g_strcmp0(icon_shown, cfg.tray_icon))
    return;
  tray_icon_load();
  g_dbus_connection_emit_signal(bus, NULL, "/StatusNotifierItem",
                                "org.kde.StatusNotifierItem", "NewIcon", NULL,
                                NULL);
  g_dbus_connection_emit_signal(bus, NULL, "/StatusNotifierItem",
                                "org.kde.StatusNotifierItem", "NewToolTip",
                                NULL, NULL);
}

/* Left click: popup. Middle click: pin the clipboard. Right click: settings.
 * Nothing on D-Bus ever exposes register contents. */
static void sni_method(GDBusConnection *c, const gchar *sender,
                       const gchar *path, const gchar *iface,
                       const gchar *method, GVariant *params,
                       GDBusMethodInvocation *inv, gpointer d) {
  (void)c;
  (void)sender;
  (void)path;
  (void)iface;
  (void)d;
  gint x = 0, y = 0;
  if (g_variant_is_of_type(params, G_VARIANT_TYPE("(ii)")))
    g_variant_get(params, "(ii)", &x, &y);
  if (g_str_equal(method, "Activate"))
    toggle_popup(PLACE_TRAY, x, y, TRUE);
  else if (g_str_equal(method, "SecondaryActivate"))
    pin_clipboard();
  else if (g_str_equal(method, "ContextMenu"))
    open_settings(NULL);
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
    return g_variant_new_string(tray_icon_name());
  if (!g_strcmp0(prop, "IconPixmap"))
    return icon_pixmap ? g_variant_ref(icon_pixmap)
                       : g_variant_new_array(G_VARIANT_TYPE("(iiay)"), NULL, 0);
  if (!g_strcmp0(prop, "IconThemePath"))
    return g_variant_new_string(icon_dir);
  if (!g_strcmp0(prop, "ItemIsMenu"))
    return g_variant_new_boolean(FALSE);
  if (!g_strcmp0(prop, "Menu"))
    return g_variant_new_object_path(has_kwin ? "/NO_DBUSMENU" : MENU_PATH);
  if (!g_strcmp0(prop, "ToolTip"))
    return g_variant_new(
        "(s@a(iiay)ss)", tray_icon_name(),
        icon_pixmap ? g_variant_ref(icon_pixmap)
                    : g_variant_new_array(G_VARIANT_TYPE("(iiay)"), NULL, 0),
        APP_NAME,
        "click: open · middle click: pin the clipboard · right click: "
        "settings");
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

/* A small menu for the tray icon outside KDE: GNOME's AppIndicator
 * extension opens the menu on a click and only "activates" on a double
 * click. Plasma keeps its click to open, right click for the settings. */
static const char menu_xml[] =
    "<node><interface name='com.canonical.dbusmenu'>"
    "<property name='Version' type='u' access='read'/>"
    "<property name='TextDirection' type='s' access='read'/>"
    "<property name='Status' type='s' access='read'/>"
    "<property name='IconThemePath' type='as' access='read'/>"
    "<method name='GetLayout'><arg type='i' direction='in'/>"
    "<arg type='i' direction='in'/><arg type='as' direction='in'/>"
    "<arg type='u' direction='out'/><arg type='(ia{sv}av)' direction='out'/>"
    "</method>"
    "<method name='GetGroupProperties'><arg type='ai' direction='in'/>"
    "<arg type='as' direction='in'/><arg type='a(ia{sv})' direction='out'/>"
    "</method>"
    "<method name='GetProperty'><arg type='i' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='v' direction='out'/></method>"
    "<method name='Event'><arg type='i' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='v' direction='in'/>"
    "<arg type='u' direction='in'/></method>"
    "<method name='EventGroup'><arg type='a(isvu)' direction='in'/>"
    "<arg type='ai' direction='out'/></method>"
    "<method name='AboutToShow'><arg type='i' direction='in'/>"
    "<arg type='b' direction='out'/></method>"
    "<method name='AboutToShowGroup'><arg type='ai' direction='in'/>"
    "<arg type='ai' direction='out'/><arg type='ai' direction='out'/>"
    "</method>"
    "<signal name='LayoutUpdated'><arg type='u'/><arg type='i'/></signal>"
    "</interface></node>";

enum { MENU_OPEN = 1, MENU_PIN, MENU_SEP, MENU_SETTINGS, MENU_QUIT };
static const char *const menu_labels[] = {
    NULL, "Open velloreg", "Pin the clipboard", NULL, "Settings…", "Quit"};

static GVariant *menu_props(int id) {
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
  if (id == 0)
    g_variant_builder_add(&b, "{sv}", "children-display",
                          g_variant_new_string("submenu"));
  else if (id == MENU_SEP)
    g_variant_builder_add(&b, "{sv}", "type",
                          g_variant_new_string("separator"));
  else
    g_variant_builder_add(&b, "{sv}", "label",
                          g_variant_new_string(menu_labels[id]));
  return g_variant_builder_end(&b);
}

static GVariant *menu_item(int id) {
  GVariantBuilder kids;
  g_variant_builder_init(&kids, G_VARIANT_TYPE("av"));
  if (id == 0)
    for (int k = MENU_OPEN; k <= MENU_QUIT; k++)
      g_variant_builder_add(&kids, "v", menu_item(k));
  return g_variant_new("(i@a{sv}av)", id, menu_props(id), &kids);
}

static gboolean menu_run(gpointer d) {
  switch (GPOINTER_TO_INT(d)) {
  case MENU_OPEN:
    toggle_popup(PLACE_CENTER, 0, 0, FALSE);
    break;
  case MENU_PIN:
    pin_clipboard();
    break;
  case MENU_SETTINGS:
    open_settings(NULL);
    break;
  case MENU_QUIT:
    g_application_quit(G_APPLICATION(app));
    break;
  default:
    break;
  }
  return G_SOURCE_REMOVE;
}

static void menu_method(GDBusConnection *c, const gchar *sender,
                        const gchar *path, const gchar *iface,
                        const gchar *method, GVariant *params,
                        GDBusMethodInvocation *inv, gpointer d) {
  (void)c;
  (void)sender;
  (void)path;
  (void)iface;
  (void)d;
  if (g_str_equal(method, "GetLayout")) {
    g_dbus_method_invocation_return_value(
        inv, g_variant_new("(u@(ia{sv}av))", 1u, menu_item(0)));
  } else if (g_str_equal(method, "GetGroupProperties")) {
    GVariantIter *ids = NULL;
    gint32 id;
    g_variant_get(params, "(aias)", &ids, NULL);
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(ia{sv})"));
    while (g_variant_iter_next(ids, "i", &id))
      if (id >= 0 && id <= MENU_QUIT)
        g_variant_builder_add(&b, "(i@a{sv})", id, menu_props(id));
    g_variant_iter_free(ids);
    g_dbus_method_invocation_return_value(
        inv, g_variant_new("(@a(ia{sv}))", g_variant_builder_end(&b)));
  } else if (g_str_equal(method, "GetProperty")) {
    gint32 id = 0;
    const char *name = NULL;
    g_variant_get(params, "(i&s)", &id, &name);
    GVariant *props = menu_props(id >= 0 && id <= MENU_QUIT ? id : 0);
    GVariant *v = g_variant_lookup_value(props, name, NULL);
    g_variant_unref(g_variant_ref_sink(props));
    if (v)
      g_dbus_method_invocation_return_value(inv, g_variant_new("(v)", v));
    else
      g_dbus_method_invocation_return_dbus_error(
          inv, "com.canonical.dbusmenu.Error", "no such property");
    if (v)
      g_variant_unref(v);
  } else if (g_str_equal(method, "Event") ||
             g_str_equal(method, "EventGroup")) {
    GVariantIter *events = NULL;
    gint32 id = 0;
    const char *ev = NULL;
    if (g_str_equal(method, "Event")) {
      g_variant_get(params, "(i&svu)", &id, &ev, NULL, NULL);
      if (g_str_equal(ev, "clicked")) /* after the menu has closed */
        g_idle_add(menu_run, GINT_TO_POINTER(id));
      g_dbus_method_invocation_return_value(inv, NULL);
      return;
    }
    g_variant_get(params, "(a(isvu))", &events);
    while (g_variant_iter_next(events, "(i&svu)", &id, &ev, NULL, NULL))
      if (g_str_equal(ev, "clicked"))
        g_idle_add(menu_run, GINT_TO_POINTER(id));
    g_variant_iter_free(events);
    g_dbus_method_invocation_return_value(inv, g_variant_new("(ai)", NULL));
  } else if (g_str_equal(method, "AboutToShow")) {
    g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", FALSE));
  } else if (g_str_equal(method, "AboutToShowGroup")) {
    g_dbus_method_invocation_return_value(inv,
                                          g_variant_new("(aiai)", NULL, NULL));
  } else {
    g_dbus_method_invocation_return_dbus_error(
        inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
  }
}

static GVariant *menu_prop(GDBusConnection *c, const gchar *sender,
                           const gchar *path, const gchar *iface,
                           const gchar *prop, GError **err, gpointer d) {
  (void)c;
  (void)sender;
  (void)path;
  (void)iface;
  (void)err;
  (void)d;
  if (!g_strcmp0(prop, "Version"))
    return g_variant_new_uint32(3);
  if (!g_strcmp0(prop, "TextDirection"))
    return g_variant_new_string("ltr");
  if (!g_strcmp0(prop, "Status"))
    return g_variant_new_string("normal");
  if (!g_strcmp0(prop, "IconThemePath"))
    return g_variant_new_strv(NULL, 0);
  return NULL;
}

static const GDBusInterfaceVTable menu_vtable = {
    menu_method, menu_prop, NULL, {0}};

static void sni_start(GDBusConnection *c) {
  icon_dir = g_build_filename(g_get_user_data_dir(), "icons", NULL);
  tray_icon_load();
  GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(sni_xml, NULL);
  if (!has_kwin) {
    GDBusNodeInfo *mi = g_dbus_node_info_new_for_xml(menu_xml, NULL);
    g_dbus_connection_register_object(c, MENU_PATH, mi->interfaces[0],
                                      &menu_vtable, NULL, NULL, NULL);
    g_dbus_node_info_unref(mi);
  }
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

/* ---- Start at login (~/.config/autostart/velloreg.desktop) ---- */
static char *autostart_path(void) {
  return g_build_filename(g_get_user_config_dir(), "autostart",
                          APP_NAME ".desktop", NULL);
}

static gboolean autostart_enabled(void) {
  char *p = autostart_path();
  GKeyFile *kf = g_key_file_new();
  gboolean on = g_key_file_load_from_file(kf, p, G_KEY_FILE_NONE, NULL) &&
                !g_key_file_get_boolean(kf, "Desktop Entry", "Hidden", NULL);
  g_key_file_free(kf);
  g_free(p);
  return on;
}

static gboolean autostart_set(gboolean on, char **why) {
  char *p = autostart_path();
  gboolean ok = TRUE;
  if (!on) {
    if (g_unlink(p) != 0 && errno != ENOENT) {
      *why = g_strdup_printf("could not remove %s", p);
      ok = FALSE;
    }
    g_free(p);
    return ok;
  }
  char *exe = g_find_program_in_path(APP_NAME);
  if (!exe)
    exe = g_file_read_link("/proc/self/exe", NULL);
  GString *q = g_string_new("\""); /* desktop-entry quoting */
  for (const char *s = exe ? exe : APP_NAME; *s; s++) {
    if (strchr("\"`$\\", *s))
      g_string_append_c(q, '\\');
    g_string_append_c(q, *s);
  }
  g_string_append_c(q, '"');
  char *text = g_strdup_printf("[Desktop Entry]\n"
                               "Type=Application\n"
                               "Name=velloreg\n"
                               "Comment=Pinned clipboard registers\n"
                               "Exec=%s\n"
                               "Icon=velloreg\n"
                               "Terminal=false\n"
                               "NoDisplay=true\n"
                               "X-KDE-autostart-phase=2\n",
                               q->str);
  char *dir = g_path_get_dirname(p);
  g_mkdir_with_parents(dir, 0700);
  GError *e = NULL;
  ok = g_file_set_contents_full(p, text, -1, G_FILE_SET_CONTENTS_CONSISTENT,
                                0644, &e);
  if (!ok) {
    *why = g_strdup_printf("could not write %s: %s", p, e->message);
    g_error_free(e);
  }
  g_free(dir);
  g_free(text);
  g_string_free(q, TRUE);
  g_free(exe);
  g_free(p);
  return ok;
}

/* ---- Applying settings ---- */
static guint cfg_save_timer;

static gboolean cfg_save_due(gpointer d) {
  (void)d;
  cfg_save_timer = 0;
  config_save();
  return G_SOURCE_REMOVE;
}

static void apply_config(void) {
  load_css();
  gtk_widget_set_size_request(frame, cfg.width, cfg.height);
  update_brand();
  update_secret_label();
  tray_icon_update();
  if (popup_visible()) {
    clipbar_refresh();
    blur_soon();
  }
}

/* A setting changed in the window: apply now, save shortly. */
static void config_changed(void) {
  apply_config();
  if (cfg_save_timer)
    g_source_remove(cfg_save_timer);
  cfg_save_timer = g_timeout_add(400, cfg_save_due, NULL);
}

/* The file was edited by hand: take it in, as if set in the window. */
static guint cfg_timer;
static GFileMonitor *cfg_mon;

static gboolean cfg_reload_due(gpointer d) {
  (void)d;
  cfg_timer = 0;
  gchar *data = NULL;
  if (!g_file_get_contents(cfg_path, &data, NULL, NULL))
    return G_SOURCE_REMOVE; /* removed, or mid-save: keep what we have */
  gboolean same = !g_strcmp0(data, cfg_last);
  g_free(data);
  if (same)
    return G_SOURCE_REMOVE; /* our own save */
  config_load();
  /* Only a clean file that names a store moves to it: a typo elsewhere (or a
   * missing key) must never send the registers back to the default path. */
  char *want = cfg_store_given && !cfg_problem ? expand_path(cfg.store) : NULL;
  if (want && g_strcmp0(want, store_path) != 0) {
    char *msg = NULL;
    if (!switch_store(cfg.store, &msg))
      g_warning("velloreg: store: %s", msg);
    g_free(msg);
  }
  g_free(want);
  g_free(cfg.store); /* always reflects the file actually in use */
  cfg.store = g_strdup(store_shown);
  apply_config();
  settings_sync();
  return G_SOURCE_REMOVE;
}

static void on_cfg_changed(GFileMonitor *m, GFile *f, GFile *o,
                           GFileMonitorEvent ev, gpointer d) {
  (void)m;
  (void)f;
  (void)o;
  (void)ev;
  (void)d;
  if (cfg_timer)
    g_source_remove(cfg_timer);
  cfg_timer = g_timeout_add(RELOAD_DEBOUNCE_MS, cfg_reload_due, NULL);
}

static void config_watch(void) {
  GFile *f = g_file_new_for_path(cfg_path);
  cfg_mon = g_file_monitor_file(f, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
  if (cfg_mon)
    g_signal_connect(cfg_mon, "changed", G_CALLBACK(on_cfg_changed), NULL);
  g_object_unref(f);
}

/* ---- Settings window ---- */
static GtkWidget *set_win, *set_stack;
static gboolean set_syncing; /* filling widgets from cfg: not a user change */
static GtkWidget *s_autostart, *s_icon, *s_icon_row, *s_icon_entry, *s_accent,
    *s_store, *s_store_msg, *s_store_info, *s_sc_msg, *s_cfg_msg;

typedef enum { BIND_BOOL, BIND_INT } BindType;
typedef struct {
  GtkWidget *w;
  void *val;
  BindType type;
} Bind;
static GArray *binds; /* Bind */

static void on_bind_bool(GObject *o, GParamSpec *ps, gpointer d) {
  (void)ps;
  if (set_syncing)
    return;
  *(gboolean *)d = gtk_switch_get_active(GTK_SWITCH(o));
  config_changed();
}

static void on_bind_int(GtkWidget *w, gpointer d) {
  if (set_syncing)
    return;
  double v = GTK_IS_SPIN_BUTTON(w)
                 ? gtk_spin_button_get_value(GTK_SPIN_BUTTON(w))
                 : gtk_range_get_value(GTK_RANGE(w));
  *(int *)d = (int)lround(v);
  config_changed();
}

static GtkWidget *bool_switch(gboolean *val) {
  GtkWidget *s = gtk_switch_new();
  gtk_widget_set_valign(s, GTK_ALIGN_CENTER);
  g_signal_connect(s, "notify::active", G_CALLBACK(on_bind_bool), val);
  Bind b = {s, val, BIND_BOOL};
  g_array_append_val(binds, b);
  return s;
}

static GtkWidget *int_spin(int *val) {
  const IntOpt *o = NULL;
  for (size_t i = 0; i < G_N_ELEMENTS(int_opts); i++)
    if (int_opts[i].val == val)
      o = &int_opts[i];
  GtkWidget *s = gtk_spin_button_new_with_range(o->min, o->max, 1);
  gtk_widget_set_valign(s, GTK_ALIGN_CENTER);
  g_signal_connect(s, "value-changed", G_CALLBACK(on_bind_int), val);
  Bind b = {s, val, BIND_INT};
  g_array_append_val(binds, b);
  return s;
}

static GtkWidget *settings_page(const char *name, const char *title) {
  GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_NEVER,
                                 GTK_POLICY_AUTOMATIC);
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_style_context_add_class(gtk_widget_get_style_context(box), "vr-page");
  g_object_set(box, "margin-start", 18, "margin-end", 18, "margin-bottom", 18,
               "margin-top", 4, NULL);
  gtk_container_add(GTK_CONTAINER(sw), box);
  gtk_stack_add_titled(GTK_STACK(set_stack), sw, name, title);
  return box;
}

static void settings_heading(GtkWidget *page, const char *text) {
  GtkWidget *l = gtk_label_new(text);
  gtk_label_set_xalign(GTK_LABEL(l), 0);
  gtk_style_context_add_class(gtk_widget_get_style_context(l), "heading");
  gtk_box_pack_start(GTK_BOX(page), l, FALSE, FALSE, 0);
}

static GtkWidget *wrap_label(const char *text, const char *cls) {
  GtkWidget *l = gtk_label_new(text);
  gtk_label_set_xalign(GTK_LABEL(l), 0);
  gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
  gtk_label_set_max_width_chars(GTK_LABEL(l), 46);
  if (cls)
    gtk_style_context_add_class(gtk_widget_get_style_context(l), cls);
  return l;
}

static GtkWidget *settings_row(GtkWidget *page, const char *title,
                               const char *hint, GtkWidget *control) {
  GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
  gtk_style_context_add_class(gtk_widget_get_style_context(row), "vr-row");
  GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
  gtk_box_pack_start(GTK_BOX(v), wrap_label(title, "title"), FALSE, FALSE, 0);
  if (hint)
    gtk_box_pack_start(GTK_BOX(v), wrap_label(hint, "hint"), FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(row), v, TRUE, TRUE, 0);
  if (control) {
    gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
    gtk_box_pack_end(GTK_BOX(row), control, FALSE, FALSE, 0);
  }
  gtk_box_pack_start(GTK_BOX(page), row, FALSE, FALSE, 0);
  return row;
}

static void set_message(GtkWidget *l, const char *msg, gboolean ok) {
  if (!l)
    return;
  GtkStyleContext *sc = gtk_widget_get_style_context(l);
  gtk_style_context_remove_class(sc, ok ? "vr-error" : "vr-ok");
  gtk_style_context_add_class(sc, ok ? "vr-ok" : "vr-error");
  gtk_label_set_text(GTK_LABEL(l), msg ? msg : "");
}

static void store_info_update(void) {
  if (!s_store_info)
    return;
  struct stat sb;
  char *s;
  if (stat_store(&sb)) {
    char *sz = size_text((gsize)sb.st_size);
    s = g_strdup_printf("%u registers · %s · mode %03o%s", items->len, sz,
                        (unsigned)(sb.st_mode & 0777),
                        store_broken ? " · has a problem" : "");
    g_free(sz);
  } else {
    s = g_strdup("the file does not exist yet");
  }
  gtk_label_set_text(GTK_LABEL(s_store_info), s);
  g_free(s);
}

static const struct {
  const char *id, *name;
} tray_icons[] = {
    {"velloreg-tray", "monochrome (follows the panel)"},
    {"velloreg-tray-purple", "purple"},
    {"velloreg-tray-dark", "dark (for light panels)"},
    {"velloreg", "logo"},
    {"custom", "custom…"},
};

static void settings_sync(void) {
  if (!set_win)
    return;
  set_syncing = TRUE;
  for (guint i = 0; i < binds->len; i++) {
    Bind *b = &g_array_index(binds, Bind, i);
    if (b->type == BIND_BOOL)
      gtk_switch_set_active(GTK_SWITCH(b->w), *(gboolean *)b->val);
    else if (GTK_IS_SPIN_BUTTON(b->w))
      gtk_spin_button_set_value(GTK_SPIN_BUTTON(b->w), *(int *)b->val);
    else
      gtk_range_set_value(GTK_RANGE(b->w), *(int *)b->val);
  }
  gtk_switch_set_active(GTK_SWITCH(s_autostart), autostart_enabled());
  gboolean builtin = FALSE;
  for (size_t i = 0; i + 1 < G_N_ELEMENTS(tray_icons); i++)
    if (g_str_equal(cfg.tray_icon, tray_icons[i].id))
      builtin = TRUE;
  gtk_combo_box_set_active_id(GTK_COMBO_BOX(s_icon),
                              builtin ? cfg.tray_icon : "custom");
  gtk_entry_set_text(GTK_ENTRY(s_icon_entry), builtin ? "" : cfg.tray_icon);
  gtk_widget_set_visible(s_icon_row, !builtin);
  GdkRGBA c;
  if (gdk_rgba_parse(&c, cfg.accent))
    gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(s_accent), &c);
  gtk_entry_set_text(GTK_ENTRY(s_store), store_shown);
  store_info_update();
  shortcut_labels();
  if (cfg_problem) {
    char *m = g_strdup_printf("the settings file %s", cfg_problem);
    set_message(s_cfg_msg, m, FALSE);
    g_free(m);
  } else {
    set_message(s_cfg_msg, NULL, TRUE);
  }
  set_syncing = FALSE;
}

static void on_autostart(GObject *o, GParamSpec *ps, gpointer d) {
  (void)ps;
  (void)d;
  if (set_syncing)
    return;
  char *why = NULL;
  if (!autostart_set(gtk_switch_get_active(GTK_SWITCH(o)), &why)) {
    set_message(s_cfg_msg, why, FALSE);
    g_free(why);
  }
}

static void apply_custom_icon(void) {
  const char *t = gtk_entry_get_text(GTK_ENTRY(s_icon_entry));
  char *v = g_strstrip(g_strdup(t));
  if (v[0] && strlen(v) < 4096) {
    g_free(cfg.tray_icon);
    cfg.tray_icon = v;
    config_changed();
  } else {
    g_free(v);
  }
}

static void on_icon_combo(GtkComboBox *cb, gpointer d) {
  (void)d;
  if (set_syncing)
    return;
  const char *id = gtk_combo_box_get_active_id(cb);
  gboolean custom = !g_strcmp0(id, "custom");
  gtk_widget_set_visible(s_icon_row, custom);
  if (custom) {
    apply_custom_icon();
    return;
  }
  g_free(cfg.tray_icon);
  cfg.tray_icon = g_strdup(id);
  config_changed();
}

static void on_icon_entry(GtkEntry *e, gpointer d) {
  (void)e;
  (void)d;
  apply_custom_icon();
}

static gboolean on_icon_entry_focus(GtkWidget *w, GdkEvent *e, gpointer d) {
  (void)w;
  (void)e;
  (void)d;
  apply_custom_icon();
  return FALSE;
}

static char *choose_file(const char *title, GtkFileChooserAction act,
                         const char *start, gboolean images) {
  GtkWidget *dlg = gtk_file_chooser_dialog_new(
      title, GTK_WINDOW(set_win), act, "cancel", GTK_RESPONSE_CANCEL,
      act == GTK_FILE_CHOOSER_ACTION_SAVE ? "use" : "open", GTK_RESPONSE_ACCEPT,
      NULL);
  gtk_file_chooser_set_show_hidden(GTK_FILE_CHOOSER(dlg), TRUE);
  if (start) {
    char *dir = g_path_get_dirname(start);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), dir);
    if (act == GTK_FILE_CHOOSER_ACTION_SAVE) {
      char *base = g_path_get_basename(start);
      gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), base);
      g_free(base);
    }
    g_free(dir);
  }
  if (images) {
    GtkFileFilter *f = gtk_file_filter_new();
    gtk_file_filter_set_name(f, "images");
    gtk_file_filter_add_pixbuf_formats(f);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), f);
  }
  char *out = NULL;
  if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT)
    out = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
  gtk_widget_destroy(dlg);
  return out;
}

static void on_icon_browse(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  char *p = choose_file("tray icon", GTK_FILE_CHOOSER_ACTION_OPEN, NULL, TRUE);
  if (!p)
    return;
  char *t = tilde(p);
  gtk_entry_set_text(GTK_ENTRY(s_icon_entry), t);
  g_free(t);
  g_free(p);
  apply_custom_icon();
}

static void on_accent(GtkColorButton *b, gpointer d) {
  (void)d;
  if (set_syncing)
    return;
  GdkRGBA c;
  gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(b), &c);
  g_free(cfg.accent);
  cfg.accent =
      g_strdup_printf("#%02x%02x%02x", (int)lround(c.red * 255),
                      (int)lround(c.green * 255), (int)lround(c.blue * 255));
  config_changed();
}

static void on_reset_look(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  for (size_t i = 0; i < G_N_ELEMENTS(int_opts); i++)
    if (int_opts[i].val == &cfg.opacity || int_opts[i].val == &cfg.radius ||
        int_opts[i].val == &cfg.width || int_opts[i].val == &cfg.height ||
        int_opts[i].val == &cfg.gap)
      *int_opts[i].val = int_opts[i].def;
  for (size_t i = 0; i < G_N_ELEMENTS(str_opts); i++)
    if (str_opts[i].val == &cfg.accent || str_opts[i].val == &cfg.tray_icon) {
      g_free(*str_opts[i].val);
      *str_opts[i].val = g_strdup(str_opts[i].def);
    }
  cfg.blur = TRUE;
  config_changed();
  settings_sync();
}

static void on_store_apply(GtkWidget *w, gpointer d) {
  (void)w;
  (void)d;
  char *msg = NULL;
  gboolean ok = switch_store(gtk_entry_get_text(GTK_ENTRY(s_store)), &msg);
  set_message(s_store_msg, msg, ok);
  g_free(msg);
  if (ok)
    gtk_entry_set_text(GTK_ENTRY(s_store), store_shown);
  store_info_update();
}

static void on_store_browse(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  char *p = choose_file("registers file", GTK_FILE_CHOOSER_ACTION_SAVE,
                        store_path, FALSE);
  if (!p)
    return;
  char *t = tilde(p);
  gtk_entry_set_text(GTK_ENTRY(s_store), t);
  g_free(t);
  g_free(p);
}

static void open_uri_of(const char *path) {
  char *uri = g_filename_to_uri(path, NULL, NULL);
  if (uri)
    g_app_info_launch_default_for_uri(uri, NULL, NULL);
  g_free(uri);
}

static void on_open_store_dir(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  char *dir = g_path_get_dirname(store_path);
  open_uri_of(dir);
  g_free(dir);
}

static void on_open_cfg_dir(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  if (!g_file_test(cfg_path, G_FILE_TEST_EXISTS))
    config_save();
  char *dir = g_path_get_dirname(cfg_path);
  open_uri_of(dir);
  g_free(dir);
}

static void record_stop(const char *msg, gboolean ok) {
  if (recording >= 0)
    block_shortcuts(FALSE);
  recording = -1;
  shortcut_labels();
  if (s_sc_msg)
    set_message(s_sc_msg, msg, ok);
}

static void record_start(int a) {
  if (!kga_ok) {
    set_message(s_sc_msg, "KDE's global shortcut service is not available",
                FALSE);
    return;
  }
  if (recording >= 0)
    record_stop(NULL, TRUE);
  recording = a;
  block_shortcuts(TRUE); /* so the current keys reach us, not KWin */
  shortcut_labels();
  set_message(s_sc_msg,
              "press the new shortcut · Esc cancels · Backspace clears", TRUE);
}

/* One key press while recording. base = the key without Shift applied. */
static void record_key(guint base, guint kv, GdkModifierType st) {
  if ((kv >= GDK_KEY_Shift_L && kv <= GDK_KEY_Hyper_R) ||
      kv == GDK_KEY_ISO_Level3_Shift)
    return; /* a modifier alone: wait for the real key */
  int mods = 0;
  if (st & GDK_SHIFT_MASK)
    mods |= QT_SHIFT;
  if (st & GDK_CONTROL_MASK)
    mods |= QT_CTRL;
  if (st & GDK_MOD1_MASK)
    mods |= QT_ALT;
  if (st & (GDK_SUPER_MASK | GDK_MOD4_MASK))
    mods |= QT_META;
  int a = recording;
  if (!mods && kv == GDK_KEY_Escape) {
    record_stop("unchanged", TRUE);
    return;
  }
  char *why = NULL;
  if (!mods && (kv == GDK_KEY_BackSpace || kv == GDK_KEY_Delete)) {
    gboolean ok = shortcut_set(a, 0, &why);
    record_stop(ok ? "shortcut cleared" : why, ok);
    g_free(why);
    return;
  }
  int key = qt_key(base);
  gboolean fkey = key >= QT_F1 && key < QT_F1 + 35;
  if (!key) {
    set_message(s_sc_msg, "that key cannot be used; try another", FALSE);
    return;
  }
  if (!(mods & (QT_CTRL | QT_ALT | QT_META)) && !fkey) {
    set_message(s_sc_msg, "add Meta, Ctrl or Alt to that key", FALSE);
    return;
  }
  gboolean ok = shortcut_set(a, key | mods, &why);
  char *t = shortcut_text(key | mods);
  char *msg = ok ? g_strdup_printf("%s saved", t) : g_strdup(why);
  record_stop(msg, ok);
  g_free(msg);
  g_free(t);
  g_free(why);
}

static gboolean on_set_key(GtkWidget *w, GdkEventKey *ev, gpointer d) {
  (void)w;
  (void)d;
  if (recording < 0)
    return FALSE;
  guint base = ev->keyval;
  gdk_keymap_translate_keyboard_state(
      gdk_keymap_get_for_display(gdk_display_get_default()),
      ev->hardware_keycode, 0, ev->group, &base, NULL, NULL, NULL);
  record_key(base, ev->keyval, ev->state);
  return TRUE;
}

static gboolean on_set_focus_out(GtkWidget *w, GdkEvent *e, gpointer d) {
  (void)w;
  (void)e;
  (void)d;
  if (recording >= 0)
    record_stop("unchanged", TRUE); /* never leave shortcuts blocked */
  return FALSE;
}

static gboolean on_set_delete(GtkWidget *w, GdkEvent *e, gpointer d) {
  (void)e;
  (void)d;
  if (recording >= 0)
    record_stop(NULL, TRUE);
  if (cfg_save_timer) { /* flush pending changes now */
    g_source_remove(cfg_save_timer);
    cfg_save_due(NULL);
  }
  gtk_widget_hide(w);
  return TRUE;
}

/* The line under the shortcut buttons. */
static void sc_status(void) {
  if (!s_sc_msg || recording >= 0)
    return;
  if (kga_ok)
    set_message(s_sc_msg, "click a shortcut to change it", TRUE);
  else if (portal_ok && portal_version >= 2)
    set_message(s_sc_msg,
                "click a shortcut to change it in your desktop's "
                "settings",
                TRUE);
  else if (portal_ok)
    set_message(s_sc_msg,
                "your desktop keeps these keys: change them in its "
                "settings (GNOME: Settings › Apps › velloreg)",
                TRUE);
  else if (portal_note) {
    char *m = g_strdup_printf("%s. Add a custom shortcut in your desktop's "
                              "keyboard settings instead (see below)",
                              portal_note);
    set_message(s_sc_msg, m, FALSE);
    g_free(m);
  } else {
    set_message(s_sc_msg, "asking the desktop for the shortcuts…", TRUE);
  }
}

static void on_record(GtkButton *b, gpointer d) {
  (void)b;
  if (kga_ok)
    record_start(GPOINTER_TO_INT(d));
  else if (portal_configure())
    set_message(s_sc_msg, "change the keys in the window your desktop opened",
                TRUE);
  else
    sc_status();
}

static void on_clear_shortcut(GtkButton *b, gpointer d) {
  (void)b;
  char *why = NULL;
  gboolean ok = shortcut_set(GPOINTER_TO_INT(d), 0, &why);
  shortcut_labels();
  set_message(s_sc_msg, ok ? "shortcut cleared" : why, ok);
  g_free(why);
}

static void on_kde_shortcuts(GtkButton *b, gpointer d) {
  (void)b;
  (void)d;
  const char *argv[] = {"systemsettings", "kcm_keys", NULL};
  g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                NULL, NULL);
}

static GtkWidget *button(const char *label, GCallback cb, gpointer d) {
  GtkWidget *b = gtk_button_new_with_label(label);
  gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
  g_signal_connect(b, "clicked", cb, d);
  return b;
}

static GtkWidget *hbox(int spacing) {
  return gtk_box_new(GTK_ORIENTATION_HORIZONTAL, spacing);
}

static void build_settings(void) {
  binds = g_array_new(FALSE, FALSE, sizeof(Bind));
  set_win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_application(GTK_WINDOW(set_win), app);
  gtk_window_set_title(GTK_WINDOW(set_win), "velloreg settings");
  gtk_window_set_icon_name(GTK_WINDOW(set_win), APP_NAME);
  gtk_window_set_default_size(GTK_WINDOW(set_win), 620, 640);
  gtk_style_context_add_class(gtk_widget_get_style_context(set_win),
                              "vr-settings");

  set_stack = gtk_stack_new();
  gtk_stack_set_transition_type(GTK_STACK(set_stack),
                                GTK_STACK_TRANSITION_TYPE_CROSSFADE);
  GtkWidget *hb = gtk_header_bar_new();
  gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(hb), TRUE);
  GtkWidget *sw = gtk_stack_switcher_new();
  gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(sw), GTK_STACK(set_stack));
  gtk_header_bar_set_custom_title(GTK_HEADER_BAR(hb), sw);
  gtk_window_set_titlebar(GTK_WINDOW(set_win), hb);

  GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_pack_start(GTK_BOX(outer), set_stack, TRUE, TRUE, 0);
  s_cfg_msg = wrap_label("", NULL);
  g_object_set(s_cfg_msg, "margin", 8, NULL);
  gtk_box_pack_end(GTK_BOX(outer), s_cfg_msg, FALSE, FALSE, 0);
  gtk_container_add(GTK_CONTAINER(set_win), outer);

  /* general */
  GtkWidget *p = settings_page("general", "general");
  settings_heading(p, "// behaviour");
  s_autostart = gtk_switch_new();
  g_signal_connect(s_autostart, "notify::active", G_CALLBACK(on_autostart),
                   NULL);
  settings_row(p, "start at login", "starts velloreg when you log in",
               s_autostart);
  settings_row(p, "close after copying",
               "off: the popup stays open so you can copy several registers",
               bool_switch(&cfg.hide_after_copy));
  settings_row(p, "ask before deleting",
               "the delete button needs a second click within 3 s",
               bool_switch(&cfg.confirm_delete));
  settings_heading(p, "// clipboard");
  settings_row(p, "show the clipboard at the top",
               "one click pins what you copied last (Ctrl+P in the popup, "
               "middle click on the tray icon, or a shortcut)",
               bool_switch(&cfg.show_clipboard));
  settings_row(p, "notify when pinning in the background",
               "a short notification when the tray icon or a shortcut pins",
               bool_switch(&cfg.notify_pin));
  settings_row(p, "clear secrets from the clipboard after (seconds)",
               "secret registers are copied with a password hint (history "
               "tools skip them) and "
               "removed again after this time",
               int_spin(&cfg.secret_secs));
  settings_row(p, "largest item to pin (MiB)",
               "images, file lists and text bigger than this are not read "
               "from the clipboard",
               int_spin(&cfg.max_item_mib));

  /* look */
  p = settings_page("look", "look");
  settings_heading(p, "// tray");
  s_icon = gtk_combo_box_text_new();
  for (size_t i = 0; i < G_N_ELEMENTS(tray_icons); i++)
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(s_icon), tray_icons[i].id,
                              tray_icons[i].name);
  g_signal_connect(s_icon, "changed", G_CALLBACK(on_icon_combo), NULL);
  settings_row(p, "tray icon", NULL, s_icon);
  GtkWidget *ib = hbox(6);
  s_icon_entry = gtk_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(s_icon_entry),
                                 "icon name or ~/path/icon.svg");
  gtk_entry_set_width_chars(GTK_ENTRY(s_icon_entry), 26);
  g_signal_connect(s_icon_entry, "activate", G_CALLBACK(on_icon_entry), NULL);
  g_signal_connect(s_icon_entry, "focus-out-event",
                   G_CALLBACK(on_icon_entry_focus), NULL);
  gtk_box_pack_start(GTK_BOX(ib), s_icon_entry, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(ib),
                     button("browse…", G_CALLBACK(on_icon_browse), NULL), FALSE,
                     FALSE, 0);
  s_icon_row = settings_row(p, "custom icon",
                            "any icon theme name, or an SVG/PNG file", ib);
  gtk_widget_show_all(s_icon_row);
  gtk_widget_set_no_show_all(s_icon_row, TRUE);
  settings_heading(p, "// popup");
  s_accent = gtk_color_button_new();
  gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(s_accent), FALSE);
  g_signal_connect(s_accent, "color-set", G_CALLBACK(on_accent), NULL);
  settings_row(p, "accent color", "Dracula purple by default", s_accent);
  GtkWidget *op =
      gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 20, 100, 1);
  gtk_scale_set_digits(GTK_SCALE(op), 0);
  gtk_scale_set_value_pos(GTK_SCALE(op), GTK_POS_RIGHT);
  gtk_widget_set_size_request(op, 180, -1);
  g_signal_connect(op, "value-changed", G_CALLBACK(on_bind_int), &cfg.opacity);
  Bind ob = {op, &cfg.opacity, BIND_INT};
  g_array_append_val(binds, ob);
  settings_row(p, "background opacity (%)", "lower shows more of the blur", op);
  settings_row(p, "blur behind the popup",
               "KDE Plasma: needs KWin's Blur desktop effect",
               bool_switch(&cfg.blur));
  settings_row(p, "corner radius", NULL, int_spin(&cfg.radius));
  settings_row(p, "width", NULL, int_spin(&cfg.width));
  settings_row(p, "height", NULL, int_spin(&cfg.height));
  settings_row(p, "distance from the panel", NULL, int_spin(&cfg.gap));
  settings_row(p, "reset the look", "back to the Dracula defaults",
               button("reset", G_CALLBACK(on_reset_look), NULL));

  /* shortcuts */
  p = settings_page("shortcuts", "shortcuts");
  settings_heading(p, "// global shortcuts");
  static const char *const hints[N_ACTIONS] = {
      "opens (or closes) the popup next to the tray icon",
      "opens (or closes) the popup where the mouse is",
      "pins what is on the clipboard now, without opening anything"};
  for (int a = 0; a < N_ACTIONS; a++) {
    if (a == ACT_POINTER && !has_kwin) /* only KWin reports the pointer */
      continue;
    GtkWidget *b = hbox(4);
    actions[a].btn = gtk_button_new_with_label("");
    gtk_style_context_add_class(gtk_widget_get_style_context(actions[a].btn),
                                "key");
    g_signal_connect(actions[a].btn, "clicked", G_CALLBACK(on_record),
                     GINT_TO_POINTER(a));
    gtk_box_pack_start(GTK_BOX(b), actions[a].btn, FALSE, FALSE, 0);
    if (kga_ok) { /* the portal has no way to clear one */
      GtkWidget *clr = gtk_button_new_from_icon_name("edit-clear-symbolic",
                                                     GTK_ICON_SIZE_BUTTON);
      gtk_widget_set_tooltip_text(clr, "clear");
      g_signal_connect(clr, "clicked", G_CALLBACK(on_clear_shortcut),
                       GINT_TO_POINTER(a));
      gtk_box_pack_start(GTK_BOX(b), clr, FALSE, FALSE, 0);
    }
    settings_row(p,
                 a == ACT_PIN ? "pin the clipboard"
                 : a == ACT_TRAY
                     ? (has_kwin ? "open next to the tray" : "open velloreg")
                     : "open at the mouse pointer",
                 a == ACT_TRAY && !has_kwin ? "opens (or closes) the popup"
                 : a == ACT_PIN && !dc_device
                     ? "pins what is on the clipboard now (the popup opens "
                       "for a moment to read it)"
                     : hints[a],
                 b);
  }
  s_sc_msg = wrap_label("", "hint");
  g_object_set(s_sc_msg, "margin-top", 10, NULL);
  gtk_box_pack_start(GTK_BOX(p), s_sc_msg, FALSE, FALSE, 0);
  sc_status();
  settings_heading(p, "// also in");
  if (kga_ok)
    settings_row(p, "System Settings › Keyboard › Shortcuts",
                 "velloreg's shortcuts are regular KDE shortcuts",
                 button("open", G_CALLBACK(on_kde_shortcuts), NULL));
  settings_row(p, "a custom shortcut in your desktop's keyboard settings",
               "works on any desktop: velloreg --toggle opens or closes the "
               "popup, velloreg --pin pins the clipboard",
               NULL);
  settings_heading(p, "// in the popup");
  settings_row(p, "Enter · Esc · ↓ · Ctrl+P · Ctrl+,",
               "copy the first match · close · go to the list · pin the "
               "clipboard · settings",
               NULL);

  /* storage */
  p = settings_page("storage", "storage");
  settings_heading(p, "// registers file");
  GtkWidget *sb = hbox(6);
  s_store = gtk_entry_new();
  gtk_entry_set_width_chars(GTK_ENTRY(s_store), 24);
  gtk_style_context_add_class(gtk_widget_get_style_context(s_store), "mono");
  g_signal_connect(s_store, "activate", G_CALLBACK(on_store_apply), NULL);
  gtk_box_pack_start(GTK_BOX(sb), s_store, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(sb),
                     button("browse…", G_CALLBACK(on_store_browse), NULL),
                     FALSE, FALSE, 0);
  GtkWidget *apply = button("apply", G_CALLBACK(on_store_apply), NULL);
  gtk_style_context_add_class(gtk_widget_get_style_context(apply),
                              "suggested-action");
  gtk_box_pack_start(GTK_BOX(sb), apply, FALSE, FALSE, 0);
  settings_row(p, "where registers are saved",
               "a file that exists is used as it is; a new path receives your "
               "registers (they are moved there). always mode 0600.",
               NULL);
  gtk_box_pack_start(GTK_BOX(p), sb, FALSE, FALSE, 6);
  s_store_msg = wrap_label("", NULL);
  gtk_box_pack_start(GTK_BOX(p), s_store_msg, FALSE, FALSE, 0);
  s_store_info = wrap_label("", "hint");
  gtk_box_pack_start(GTK_BOX(p), s_store_info, FALSE, FALSE, 4);
  settings_row(p, "open the folder", NULL,
               button("open", G_CALLBACK(on_open_store_dir), NULL));
  settings_heading(p, "// settings file");
  char *cp = tilde(cfg_path);
  settings_row(p, cp,
               "plain JSON, read again whenever it changes; edit it by hand "
               "if you like",
               button("open folder", G_CALLBACK(on_open_cfg_dir), NULL));
  g_free(cp);

  /* about */
  p = settings_page("about", "about");
  GtkWidget *wm = gtk_label_new(NULL);
  gtk_style_context_add_class(gtk_widget_get_style_context(wm), "wordmark");
  gtk_label_set_markup(GTK_LABEL(wm),
                       "<span foreground='#bd93f9' weight='bold'>vello</span>"
                       "<span foreground='#f8f8f2' weight='bold'>reg</span>"
                       "<span foreground='#ff79c6'>_</span>");
  g_object_set(wm, "margin-top", 24, NULL);
  gtk_box_pack_start(GTK_BOX(p), wm, FALSE, FALSE, 0);
  GtkWidget *tag = gtk_label_new("// pinned registers for your clipboard");
  gtk_style_context_add_class(gtk_widget_get_style_context(tag), "hint");
  gtk_style_context_add_class(gtk_widget_get_style_context(tag), "mono");
  gtk_box_pack_start(GTK_BOX(p), tag, FALSE, FALSE, 4);
  settings_heading(p, "// version");
  gtk_box_pack_start(
      GTK_BOX(p), wrap_label(APP_NAME " " APP_VERSION " · MIT license", "mono"),
      FALSE, FALSE, 0);
  settings_heading(p, "// command line");
  gtk_box_pack_start(
      GTK_BOX(p),
      wrap_label("velloreg --toggle      popup next to the tray\n"
                 "velloreg --pointer     popup at the mouse\n"
                 "velloreg --pin         pin the clipboard\n"
                 "velloreg --settings    this window\n"
                 "velloreg --list        list registers\n"
                 "velloreg --quit        quit",
                 "mono"),
      FALSE, FALSE, 0);

  g_signal_connect(set_win, "key-press-event", G_CALLBACK(on_set_key), NULL);
  g_signal_connect(set_win, "focus-out-event", G_CALLBACK(on_set_focus_out),
                   NULL);
  g_signal_connect(set_win, "delete-event", G_CALLBACK(on_set_delete), NULL);
  gtk_widget_show_all(outer);
  gtk_widget_show_all(hb);
}

static void open_settings(const char *page) {
  if (!set_win)
    build_settings();
  settings_sync();
  if (page && gtk_stack_get_child_by_name(GTK_STACK(set_stack), page))
    gtk_stack_set_visible_child_name(GTK_STACK(set_stack), page);
  gtk_window_present(GTK_WINDOW(set_win));
}

/* ---- Application ---- */
static void print_items(GPtrArray *list, GApplicationCommandLine *cl) {
  for (guint i = 0; i < list->len; i++) {
    Item *it = list->pdata[i];
    char *title = NULL, *prev = NULL;
    describe(it->kind, it->secret, it->label, it->text, it->png, it->w, it->h,
             &title, &prev);
    const char *kind = it->secret               ? "secret"
                       : it->kind == KIND_IMAGE ? "image"
                       : it->kind == KIND_FILES ? "files"
                                                : "text";
    char *line = g_strdup_printf("r%u\t%s\t%s\n", i, kind, title);
    if (cl)
      g_application_command_line_print(cl, "%s", line);
    else
      g_print("%s", line);
    g_free(line);
    g_free(title);
    g_free(prev);
  }
}

/* SIGTERM (logout, systemd, kill) runs the normal shutdown. */
static gboolean on_signal(gpointer d) {
  g_application_quit(G_APPLICATION(d));
  return G_SOURCE_CONTINUE;
}

static gboolean name_owned(const char *name) {
  gboolean owned = FALSE;
  GVariant *r = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", name),
      G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
  if (r) {
    g_variant_get(r, "(b)", &owned);
    g_variant_unref(r);
  }
  return owned;
}

static void on_startup(GApplication *a, gpointer d) {
  (void)d;
  g_application_hold(a);
  g_unix_signal_add(SIGTERM, on_signal, a);
  g_unix_signal_add(SIGINT, on_signal, a);
  g_unix_signal_add(SIGHUP, on_signal, a);
  bus = g_application_get_dbus_connection(a);

  GdkDisplay *dpy = gdk_display_get_default();
  if (GDK_IS_WAYLAND_DISPLAY(dpy)) {
    struct wl_display *wd = gdk_wayland_display_get_wl_display(dpy);
    struct wl_registry *reg = wl_display_get_registry(wd);
    wl_registry_add_listener(reg, &reg_listener, NULL);
    wl_display_roundtrip(wd);
    dc_start(dpy);
  }
  if (!dc_device) /* GTK reads the clipboard instead */
    g_signal_connect(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), "owner-change",
                     G_CALLBACK(on_owner_change), NULL);
  has_kwin = bus && name_owned("org.kde.KWin");
  if (bus && !has_kwin) /* before the registers are loaded: see portal_lock */
    portal_start();

  if (!g_file_test(cfg_path, G_FILE_TEST_EXISTS))
    config_save(); /* every option, with its default, ready to edit */
  store_init();
  load_css();
  build_window();
  rebuild_list();
  store_watch();
  config_watch();

  if (bus) {
    sni_start(bus);
    if (has_kwin) {
      pointer_start();
      shortcuts_start();
    }
  }
  g_message("velloreg %s: clipboard via %s, popup as %s, shortcuts via %s",
            APP_VERSION, dc_device ? "data-control" : "GTK",
            gtk_layer_is_supported() ? "a layer surface" : "a window",
            kga_ok           ? "KDE"
            : portal_version ? "the desktop portal"
                             : "custom shortcuts only");
}

static void on_shutdown(GApplication *a, gpointer d) {
  (void)a;
  (void)d;
  if (cfg_save_timer) {
    g_source_remove(cfg_save_timer);
    cfg_save_due(NULL);
  }
  if (bus) {
    shortcuts_stop();
    if (pointer_js_path)
      g_unlink(pointer_js_path);
  }
  clip_drop();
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
  /* at:X  margin:N  search:TEXT  select:N  new:NAME:SECRET  save  delN
   * edit:N  pointer  place:X:Y  center  pin  settings[:PAGE]  store:PATH
   * key:ACTION:KEYVAL:STATE  shortcut:ACTION:QTKEY */
  char **a = g_strsplit(step, ":", 4);
  const char *cmd = a[0], *arg = a[0] ? a[1] : NULL;
  if (!g_strcmp0(cmd, "at") && arg) {
    show_popup(PLACE_TRAY, (int)g_ascii_strtoll(arg, NULL, 10), 20, TRUE);
  } else if (!g_strcmp0(cmd, "margin") && arg) {
    cfg.gap = (int)g_ascii_strtoll(arg, NULL, 10);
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
  } else if (!g_strcmp0(cmd, "edit") && arg) {
    open_editor((int)g_ascii_strtoll(arg, NULL, 10));
  } else if (!g_strcmp0(cmd, "save")) {
    on_save(NULL, NULL);
  } else if (!g_strcmp0(cmd, "pointer")) {
    toggle_at_pointer();
  } else if (!g_strcmp0(cmd, "place") && arg && a[2]) {
    show_popup(PLACE_POINTER, (int)g_ascii_strtoll(arg, NULL, 10),
               (int)g_ascii_strtoll(a[2], NULL, 10), TRUE);
  } else if (!g_strcmp0(cmd, "center")) {
    show_popup(PLACE_CENTER, 0, 0, FALSE);
  } else if (!g_strcmp0(cmd, "pin")) {
    pin_clipboard();
  } else if (!g_strcmp0(cmd, "settings")) {
    open_settings(arg);
  } else if (!g_strcmp0(cmd, "store") && arg) {
    char *msg = NULL;
    gboolean ok = switch_store(arg, &msg);
    g_message("velloreg-test: store %s: %s", ok ? "ok" : "failed", msg);
    g_free(msg);
  } else if (!g_strcmp0(cmd, "key") && arg && a[2] && a[3]) {
    record_start((int)g_ascii_strtoll(arg, NULL, 10));
    guint kv = (guint)g_ascii_strtoull(a[2], NULL, 0);
    record_key(kv, kv, (GdkModifierType)g_ascii_strtoull(a[3], NULL, 0));
    g_message("velloreg-test: key: %s",
              gtk_label_get_text(GTK_LABEL(s_sc_msg)));
  } else if (!g_strcmp0(cmd, "shortcut") && arg && a[2]) {
    char *why = NULL;
    gboolean ok = shortcut_set((int)g_ascii_strtoll(arg, NULL, 10),
                               (int)g_ascii_strtoll(a[2], NULL, 0), &why);
    g_message("velloreg-test: shortcut %s %s", ok ? "ok" : "failed",
              why ? why : "");
    g_free(why);
  } else if (!g_strcmp0(cmd, "image") && arg) {
    gchar *d = NULL;
    gsize n = 0;
    Fetch f = {0};
    if (g_file_get_contents(arg, &d, &n, NULL)) {
      gboolean ok = image_from((const guint8 *)d, n, &f);
      g_message("velloreg-test: image ok=%d %dx%d too_big=%d png=%zu", ok, f.w,
                f.h, f.too_big, f.png ? g_bytes_get_size(f.png) : 0);
      g_clear_pointer(&f.png, g_bytes_unref);
    }
    g_free(d);
  } else if (!g_strcmp0(cmd, "autostart") && arg) {
    char *why = NULL;
    gboolean ok = autostart_set(g_str_equal(arg, "1"), &why);
    g_message("velloreg-test: autostart %s enabled=%d %s", ok ? "ok" : "failed",
              autostart_enabled(), why ? why : "");
    g_free(why);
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
    show_popup(PLACE_TRAY, 0, 0, FALSE);
    g_timeout_add(600, test_activate, GINT_TO_POINTER(n - 1));
    return 0;
  }
  const char *step = NULL;
  if (g_variant_dict_lookup(o, "test-step", "&s", &step)) {
    test_step(step);
    return 0;
  }
#endif
  if (g_variant_dict_contains(o, "settings"))
    open_settings(NULL);
  else if (g_variant_dict_contains(o, "pin"))
    pin_clipboard();
  else if (g_variant_dict_contains(o, "pointer"))
    toggle_at_pointer();
  else if (g_variant_dict_contains(o, "toggle") || !first)
    toggle_popup(PLACE_TRAY, 0, 0, FALSE);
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
  cfg_path =
      g_build_filename(g_get_user_config_dir(), APP_NAME, "config.json", NULL);
  config_load();
  char *sp = expand_path(cfg.store);
  if (!sp) {
    g_warning("velloreg: \"store\" in %s must be an absolute path or start "
              "with ~/; using ~/%s",
              cfg_path, STORE_NAME);
    sp = g_build_filename(g_get_home_dir(), STORE_NAME, NULL);
  }
  set_store_path(sp);
  g_free(cfg.store);
  cfg.store = g_strdup(store_shown);
  items = new_items();

  app = gtk_application_new(APP_ID, G_APPLICATION_HANDLES_COMMAND_LINE);
  const GOptionEntry opts[] = {
      {"toggle", 't', 0, G_OPTION_ARG_NONE, NULL,
       "Toggle the popup next to the tray", NULL},
      {"pointer", 'p', 0, G_OPTION_ARG_NONE, NULL,
       "Toggle the popup at the mouse pointer", NULL},
      {"pin", 0, 0, G_OPTION_ARG_NONE, NULL,
       "Pin what is on the clipboard as a new register", NULL},
      {"settings", 's', 0, G_OPTION_ARG_NONE, NULL, "Open the settings window",
       NULL},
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
  g_signal_connect(app, "shutdown", G_CALLBACK(on_shutdown), NULL);
  g_signal_connect(app, "command-line", G_CALLBACK(on_cmdline), NULL);
  int rc = g_application_run(G_APPLICATION(app), argc, argv);
  g_object_unref(app);
  return rc;
}
