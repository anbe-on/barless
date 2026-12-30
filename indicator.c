/* indicator.c - the always-on top-right indicator + Hyprland IPC watcher.
 *
 * Shows: HH:MM   CPU temp   battery square (+ direction arrow + watts).
 * Also watches Hyprland and opens/closes the card (card.c) when the active
 * workspace has no windows. */
#include "barless.h"
#include <glib-unix.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

static GtkWidget *win, *root, *row, *time_l, *temp_l, *bat_da, *arrow_l, *watts_l;
static GtkWidget *net_da;                 /* #net: the speed, two small lines that together are no taller than one line of text */
static char net_vs[16] = "0.00";
static const char *net_us = "KB/S";
static int net_mode = 0;                 /* 0 auto, 1 down, 2 total */
static gboolean net_up = FALSE;
static int m_top, m_right, shift_px, shift_ix = 0;
static gboolean dodge_on, dodged = FALSE;
static int dodge_ms;
static guint dodge_id = 0;
static int bat_cap = 0;
static double track_alpha;
static int radius;
static int bat_mid, bat_low, temp_warm, temp_hot;
static gboolean show_temp, show_watts, bat_square, bat_arrow;
static gboolean expanded = FALSE, demo = FALSE;
static char *bat_col_ok = NULL, *bat_col_mid = NULL, *bat_col_low = NULL;

/* ================================================================== */
/* Hyprland IPC (plain unix sockets, no deps)                          */
/* ================================================================== */
static int hypr_connect(const char *name) {
    const char *sig = g_getenv("HYPRLAND_INSTANCE_SIGNATURE"), *xrd = g_getenv("XDG_RUNTIME_DIR");
    if (!sig || !xrd) return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    int n = snprintf(a.sun_path, sizeof a.sun_path, "%s/hypr/%s/%s", xrd, sig, name);
    if (n <= 0 || (size_t)n >= sizeof a.sun_path) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

/* One request/response on the command socket (what hyprctl does). NULL on failure. */
static char *hypr_request(const char *cmd) {
    int fd = hypr_connect(".socket.sock");
    if (fd < 0) return NULL;
    struct timeval tv = { 0, 300000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (write(fd, cmd, strlen(cmd)) < 0) { close(fd); return NULL; }
    GString *s = g_string_new(NULL);
    char buf[2048];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) g_string_append_len(s, buf, n);
    close(fd);
    if (s->len == 0) { g_string_free(s, TRUE); return NULL; }
    return g_string_free(s, FALSE);
}

static double json_num(const char *json, const char *key, double def) {
    char pat[32];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p || !(p = strchr(p, ':'))) return def;
    char *end;
    double v = strtod(p + 1, &end);
    return end == p + 1 ? def : v;
}

static int active_ws_windows(void) {
    char *r = hypr_request("j/activeworkspace");
    if (!r) return -1;
    int n = (int)json_num(r, "windows", -1);
    g_free(r);
    return n;
}

gboolean hypr_cursor(double *x, double *y) {
    char *r = hypr_request("j/cursorpos");
    if (!r) return FALSE;
    *x = json_num(r, "x", -1e9);
    *y = json_num(r, "y", -1e9);
    g_free(r);
    return *x > -1e8;
}

void hypr_info(void) {
    const char *sig = g_getenv("HYPRLAND_INSTANCE_SIGNATURE");
    g_print("hyprland:   %s\n", sig ? sig : "(HYPRLAND_INSTANCE_SIGNATURE not set: dashboard auto-open disabled)");
    if (!sig) return;
    int n = active_ws_windows();
    g_print("workspace:  %s\n", n < 0 ? "(could not query the command socket)" : "");
    if (n >= 0) g_print("            %d window(s) on the active workspace\n", n);
}

/* ================================================================== */
/* The card: opens on an empty workspace, closes when a window appears */
/* ================================================================== */
static guint recheck_id = 0;

static void schedule_recheck(guint ms);

static gboolean recheck(gpointer d) {
    (void)d;
    recheck_id = 0;
    int n = active_ws_windows();
    if (n < 0) return G_SOURCE_REMOVE;
    if (n == 0) card_open();
    else card_close();
    return G_SOURCE_REMOVE;
}

static void schedule_recheck(guint ms) {
    if (!recheck_id) recheck_id = g_timeout_add(ms, recheck, NULL);
}

static gboolean ev_is(const char *line, const char *name) {
    size_t n = strlen(name);
    return !strncmp(line, name, n) && line[n] == '>' && line[n + 1] == '>';
}

static gboolean relevant_event(const char *line) {
    static const char *const names[] = {
        "workspace", "workspacev2", "createworkspace", "createworkspacev2",
        "destroyworkspace", "destroyworkspacev2", "openwindow", "closewindow",
        "movewindow", "movewindowv2", "focusedmon", "focusedmonv2",
        "activespecial", "activespecialv2", "monitoradded", "monitorremoved", NULL };
    for (int i = 0; names[i]; i++) if (ev_is(line, names[i])) return TRUE;
    return FALSE;
}

static GString *evbuf = NULL;

static gboolean on_hypr_events(gint fd, GIOCondition cond, gpointer d) {
    (void)d;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof buf);
    if (n <= 0 || (cond & (G_IO_HUP | G_IO_ERR))) {      /* Hyprland went away: the session is ending */
        gtk_main_quit();
        return G_SOURCE_REMOVE;
    }
    g_string_append_len(evbuf, buf, n);
    char *nl;
    while ((nl = memchr(evbuf->str, '\n', evbuf->len))) {
        *nl = '\0';
        if (relevant_event(evbuf->str)) schedule_recheck(80);   /* debounce bursts */
        g_string_erase(evbuf, 0, (nl - evbuf->str) + 1);
    }
    return G_SOURCE_CONTINUE;
}

static void hypr_watch_start(void) {
    int fd = hypr_connect(".socket2.sock");
    if (fd < 0) {
        g_printerr("barless: Hyprland event socket not available: dashboard will not auto-open\n");
        return;
    }
    evbuf = g_string_new(NULL);
    g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_hypr_events, NULL);
    schedule_recheck(50);
}

/* ================================================================== */
/* Indicator window                                                    */
/* ================================================================== */
static void set_state_class(GtkWidget *w, const char *cls) {
    GtkStyleContext *sc = gtk_widget_get_style_context(w);
    static const char *const all[] = { "ok", "mid", "low", NULL };
    for (int i = 0; all[i]; i++) gtk_style_context_remove_class(sc, all[i]);
    if (cls) gtk_style_context_add_class(sc, cls);
}

static void set_temp_class(const char *cls) {
    GtkStyleContext *sc = gtk_widget_get_style_context(temp_l);
    gtk_style_context_remove_class(sc, "warm");
    gtk_style_context_remove_class(sc, "hot");
    if (cls) gtk_style_context_add_class(sc, cls);
}

static void rrect(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r,     r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0,         G_PI / 2);
    cairo_arc(cr, x + r,     y + h - r, r, G_PI / 2,  G_PI);
    cairo_arc(cr, x + r,     y + r,     r, G_PI,      3 * G_PI / 2);
    cairo_close_path(cr);
}

/* The battery square: dim track + fill from the bottom. Colour comes from CSS `color`. */
static gboolean bat_draw(GtkWidget *w, cairo_t *cr, gpointer d) {
    (void)d;
    double W = gtk_widget_get_allocated_width(w), H = gtk_widget_get_allocated_height(w);
    double s = MIN(W, H), x = (W - s) / 2, y = (H - s) / 2;
    GtkStyleContext *sc = gtk_widget_get_style_context(w);
    GdkRGBA c;
    gtk_style_context_get_color(sc, gtk_style_context_get_state(sc), &c);

    rrect(cr, x, y, s, s, radius);
    cairo_set_source_rgba(cr, c.red, c.green, c.blue, c.alpha * track_alpha);
    cairo_fill(cr);

    double fh = s * bat_cap / 100.0;
    if (fh > 0.5) {
        cairo_save(cr);
        cairo_rectangle(cr, x, y + s - fh, s, fh);
        cairo_clip(cr);
        rrect(cr, x, y, s, s, radius);
        cairo_set_source_rgba(cr, c.red, c.green, c.blue, c.alpha);
        cairo_fill(cr);
        cairo_restore(cr);
    }
    return TRUE;
}

static void update_clock(void) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char b[16];
    strftime(b, sizeof b, "%H:%M", &tm);
    if (strcmp(b, gtk_label_get_text(GTK_LABEL(time_l)))) gtk_label_set_text(GTK_LABEL(time_l), b);
}

static gboolean clock_tick(gpointer d) {
    (void)d;
    update_clock();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);       /* sleep until just after the next minute starts */
    long ms = (60 - ts.tv_sec % 60) * 1000L - ts.tv_nsec / 1000000L + 30;
    g_timeout_add(ms, clock_tick, NULL);
    return G_SOURCE_REMOVE;
}

/* both lines are laid out by their ink (the digits / capitals themselves), so the pair is as tall as ~one line of the clock */
static PangoLayout *net_layout(GtkWidget *w, const char *t, double scale) {
    PangoLayout *l = gtk_widget_create_pango_layout(w, t);
    PangoAttrList *al = pango_attr_list_new();
    pango_attr_list_insert(al, pango_attr_scale_new(scale));
    pango_layout_set_attributes(l, al);
    pango_attr_list_unref(al);
    return l;
}
#define NET_SC_VAL 0.82
#define NET_SC_UNIT 0.54
static gboolean net_draw(GtkWidget *w, cairo_t *cr, gpointer d) {
    (void)d;
    int W = gtk_widget_get_allocated_width(w), H = gtk_widget_get_allocated_height(w);
    GtkStyleContext *sc = gtk_widget_get_style_context(w);
    GdkRGBA c;
    gtk_style_context_get_color(sc, gtk_style_context_get_state(sc), &c);
    PangoRectangle iv, ilog, iu, ulog;
    PangoLayout *lv = NULL, *lu = NULL;
    int gap = 1;
    double f = 1.0;
    for (int pass = 0; pass < 6; pass++) {                   /* never cut: shrink both lines until their ink fits the height we got */
        if (lv) { g_object_unref(lv); g_object_unref(lu); }
        lv = net_layout(w, net_vs, NET_SC_VAL * f);
        lu = net_layout(w, net_us, NET_SC_UNIT * f);
        pango_layout_get_pixel_extents(lv, &iv, &ilog);
        pango_layout_get_pixel_extents(lu, &iu, &ulog);
        int tot = iv.height + gap + iu.height;
        if (tot <= H - 2) break;
        f *= MAX(0.6, (double)(H - 2) / tot);
    }
    double y0 = (H - (iv.height + gap + iu.height)) / 2.0;
    gdk_cairo_set_source_rgba(cr, &c);
    cairo_move_to(cr, (W - ilog.width) / 2.0, y0 - iv.y);
    pango_cairo_show_layout(cr, lv);
    cairo_set_source_rgba(cr, c.red, c.green, c.blue, c.alpha * 0.7);        /* the unit a little dimmer */
    cairo_move_to(cr, (W - ulog.width) / 2.0, y0 + iv.height + gap - iu.y);
    pango_cairo_show_layout(cr, lu);
    g_object_unref(lv); g_object_unref(lu);
    return TRUE;
}

/* ---- network speed, two small lines: "0.42" over "MB/S". 4 characters, decimal units: <100 KB/s in KB/S, then MB/S, then GB/S ---- */
static void net_fmt(double bps, char *val, size_t vl, const char **unit) {
    double kb = bps / 1000.0;
    if (kb < 99.95) {
        *unit = "KB/S";
        if (kb < 9.995) snprintf(val, vl, "%.2f", kb); else snprintf(val, vl, "%.1f", kb);
        return;
    }
    double mb = kb / 1000.0;
    if (mb < 999.5) {
        *unit = "MB/S";
        if (mb < 9.995) snprintf(val, vl, "%.2f", mb);
        else if (mb < 99.95) snprintf(val, vl, "%.1f", mb);
        else snprintf(val, vl, "%.0f", mb);
        return;
    }
    *unit = "GB/S";
    snprintf(val, vl, "%.2f", mb / 1000.0);
}

static gboolean net_tick(gpointer d) {
    (void)d;
    double down = 0, up = 0;
    net_read_slot(1, &down, &up);
    double v = down;
    gboolean show_up = FALSE;
    if (net_mode == 2) v = down + up;
    else if (net_mode == 0 && up > down * 2.0 && up > 2000.0) { v = up; show_up = TRUE; }   /* upload only when it clearly leads */
    char b[16];
    const char *unit;
    net_fmt(v, b, sizeof b, &unit);
    if (strcmp(b, net_vs) || unit != net_us) {
        snprintf(net_vs, sizeof net_vs, "%s", b);
        net_us = unit;
        gtk_widget_queue_draw(net_da);
    }
    if (show_up != net_up) {
        net_up = show_up;
        GtkStyleContext *sc = gtk_widget_get_style_context(net_da);
        if (show_up) { gtk_style_context_add_class(sc, "up"); gtk_style_context_remove_class(sc, "down"); }
        else { gtk_style_context_remove_class(sc, "up"); gtk_style_context_add_class(sc, "down"); }
        gtk_widget_set_tooltip_text(net_da, show_up ? "Network: upload" : net_mode == 2 ? "Network: download + upload" : "Network: download");
    }
    return G_SOURCE_CONTINUE;
}

static gboolean sensor_tick(gpointer d) {
    (void)d;
    if (show_temp) {
        int t = temp_read();
        if (t < 0) {
            gtk_widget_set_visible(temp_l, FALSE);
        } else {
            char b[16];
            snprintf(b, sizeof b, "%d\xc2\xb0", t);
            if (strcmp(b, gtk_label_get_text(GTK_LABEL(temp_l)))) gtk_label_set_text(GTK_LABEL(temp_l), b);
            gtk_widget_set_visible(temp_l, TRUE);
            set_temp_class(t >= temp_hot ? "hot" : t >= temp_warm ? "warm" : NULL);
        }
    }

    BatInfo b;
    bat_read(&b);
    gtk_widget_set_visible(bat_da, b.present && bat_square);
    if (!b.present) {
        gtk_widget_set_visible(arrow_l, FALSE);
        gtk_widget_set_visible(watts_l, FALSE);
        return G_SOURCE_CONTINUE;
    }
    const char *cls = b.cap <= bat_low ? "low" : b.cap <= bat_mid ? "mid" : "ok";
    set_state_class(bat_da, cls);
    set_state_class(arrow_l, cls);
    set_state_class(watts_l, cls);
    if (b.cap != bat_cap) { bat_cap = b.cap; }
    gtk_widget_queue_draw(bat_da);
    gtk_widget_queue_draw(arrow_l);
    gtk_widget_queue_draw(watts_l);

    /* direction of power flow: up = charging, down = discharging, nothing when idle/full */
    /* in arrow-only style the arrow is the whole battery indicator, so idle/full shows a dot */
    const char *arrow = b.charging ? "\xe2\x96\xb2" : b.discharging ? "\xe2\x96\xbc" : bat_arrow ? "\xe2\x97\x8f" : "";
    if (strcmp(arrow, gtk_label_get_text(GTK_LABEL(arrow_l)))) gtk_label_set_text(GTK_LABEL(arrow_l), arrow);
    gtk_widget_set_visible(arrow_l, arrow[0] != '\0');

    char w[24];
    snprintf(w, sizeof w, "%.1fW", b.watts);
    if (strcmp(w, gtk_label_get_text(GTK_LABEL(watts_l)))) gtk_label_set_text(GTK_LABEL(watts_l), w);
    gtk_widget_set_visible(watts_l, show_watts && (b.charging || b.discharging));

    char tip[96];
    if (b.charging)
        snprintf(tip, sizeof tip, "Battery: %d%% charging (%.1fW%s%s)", b.cap, b.watts, b.rem[0] ? ", " : "", b.rem);
    else if (b.discharging)
        snprintf(tip, sizeof tip, "Battery: %d%% discharging (%.1fW%s%s)", b.cap, b.watts, b.rem[0] ? ", " : "", b.rem);
    else
        snprintf(tip, sizeof tip, "Battery: %d%% (idle/full)", b.cap);
    gtk_widget_set_tooltip_text(arrow_l, tip);
    gtk_widget_set_tooltip_text(bat_da, tip);

    return G_SOURCE_CONTINUE;
}

/* ---- position: top-right (home) or top-centre (dodged), plus OLED shift ---- */
static void apply_margins(void) {
    static const int ox[4] = { 0, 1, 1, 0 }, oy[4] = { 0, 0, 1, 1 };
    int sx = ox[shift_ix] * shift_px, sy = oy[shift_ix] * shift_px;
    gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, m_top + sy);
    gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, dodged ? 0 : m_right + sx);
}

static gboolean shift_tick(gpointer d) {
    (void)d;
    if (expanded) return G_SOURCE_CONTINUE;
    shift_ix = (shift_ix + 1) % 4;
    apply_margins();
    return G_SOURCE_CONTINUE;
}

static void set_input(gboolean on) {
    if (on) {
        gtk_widget_input_shape_combine_region(win, NULL);
    } else {
        cairo_region_t *empty = cairo_region_create();
        gtk_widget_input_shape_combine_region(win, empty);
        cairo_region_destroy(empty);
    }
}

static void home_rect(GdkRectangle *r) {
    GdkDisplay *d = gdk_display_get_default();
    GdkWindow *gw = gtk_widget_get_window(win);
    GdkMonitor *m = gw ? gdk_display_get_monitor_at_window(d, gw) : NULL;
    if (!m) m = gdk_display_get_monitor(d, 0);
    GdkRectangle g = { 0, 0, 0, 0 };
    if (m) gdk_monitor_get_geometry(m, &g);
    int w = gtk_widget_get_allocated_width(win), h = gtk_widget_get_allocated_height(win);
    r->x = g.x + g.width - m_right - shift_px - w;
    r->y = g.y + m_top;
    r->width = w + shift_px;
    r->height = h + shift_px;
}

static gboolean dodge_check(gpointer d) {
    (void)d;
    double x, y;
    if (hypr_cursor(&x, &y)) {
        GdkRectangle r;
        home_rect(&r);
        const int pad = 12;
        if (x >= r.x - pad && x <= r.x + r.width + pad && y >= r.y - pad && y <= r.y + r.height + pad)
            return G_SOURCE_CONTINUE;          /* pointer is still parked there: stay away */
    }
    dodge_id = 0;
    dodged = FALSE;
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    apply_margins();
    set_input(TRUE);
    return G_SOURCE_REMOVE;
}

static gboolean on_enter(GtkWidget *w, GdkEventCrossing *e, gpointer d) {
    (void)w; (void)e; (void)d;
    if (!dodge_on || dodged || expanded) return FALSE;
    dodged = TRUE;
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);   /* only TOP => centred */
    apply_margins();
    set_input(FALSE);                       /* while away it never blocks clicks */
    dodge_id = g_timeout_add(dodge_ms, dodge_check, NULL);
    return FALSE;
}

/* After collapsing, the indicator fades in from 0 once the compositor has (probably) finished resizing the
 * surface, so a layer-resize animation of Hyprland happens while it is still invisible.
 * [indicator] reveal_delay_ms (stay invisible) and reveal_ms (fade-in length). */
static int reveal_delay = 250, reveal_ms = 150;
static guint reveal_id = 0;
static gint64 reveal_t0 = 0;

static gboolean reveal_step(gpointer d) {
    (void)d;
    double t = (g_get_monotonic_time() - reveal_t0) / 1000.0 - reveal_delay;
    if (t < 0) return G_SOURCE_CONTINUE;                   /* window is unmapped: nothing at all is on screen */
    if (!gtk_widget_get_visible(win)) gtk_widget_show(win);
    double o = t <= 0 ? 0.0 : (reveal_ms <= 0 || t >= reveal_ms) ? 1.0 : t / reveal_ms;
    gtk_widget_set_opacity(row, o);
    if (o >= 1.0) { reveal_id = 0; return G_SOURCE_REMOVE; }
    return G_SOURCE_CONTINUE;
}

/* ---- expand / collapse: ONE window. The indicator row hides, the card takes its place ---- */
void indicator_demo(void) { demo = TRUE; }

GtkWidget *indicator_expand(GtkWidget *card, int top, int right) {
    expanded = TRUE;
    if (reveal_id) { g_source_remove(reveal_id); reveal_id = 0; }
    gtk_widget_set_opacity(row, 1.0);
    gtk_widget_show(win);                                  /* may still be unmapped from the last collapse */
    if (dodge_id) { g_source_remove(dodge_id); dodge_id = 0; }
    dodged = FALSE;
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, top);
    gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, right);
    gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_BOTTOM);   /* windows always cover it */
    set_input(TRUE);
    gtk_widget_set_name(win, "dashboard");                 /* CSS: window#dashboard instead of window#indicator */
    gtk_widget_hide(row);
    gtk_box_pack_start(GTK_BOX(root), card, FALSE, FALSE, 0);
    return win;
}

static void restore_indicator(void) {
    gtk_widget_set_name(win, "indicator");
    gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_TOP);
    apply_margins();
    gtk_widget_set_opacity(row, reveal_delay > 0 || reveal_ms > 0 ? 0.0 : 1.0);
    gtk_widget_show(row);
    gtk_window_resize(GTK_WINDOW(win), 1, 1);              /* shrink back to the indicator */
    if (reveal_delay > 0 || reveal_ms > 0) {
        gtk_widget_hide(win);                              /* unmapped while it shrinks: no stale / blurred / dark surface */
        reveal_t0 = g_get_monotonic_time();
        if (!reveal_id) reveal_id = g_timeout_add(16, reveal_step, NULL);
    }
}

void indicator_collapse(GtkWidget *card) {
    expanded = FALSE;
    if (card) gtk_widget_destroy(card);
    restore_indicator();
}

/* ---- launcher / card stage ----
 * The stage lives in a window of its own (swin, screen-sized). The indicator window is never resized, moved or hidden by it:
 * its row is just dimmed, and a picture of it (snap) rides on the shape. So the shape grows out of the indicator and shrinks
 * back onto it, and the hand-off at the end is between two identical pictures. */
static GtkWidget *swin = NULL, *snap = NULL;
static cairo_surface_t *snap_surf = NULL;
static guint a_hide_id = 0;
static gboolean row_dim = FALSE;

GtkWidget *indicator_row(void) { return snap ? snap : row; }
void indicator_recheck(void) { schedule_recheck(150); }
gboolean indicator_row_dim(void) { return row_dim; }

static gboolean a_hide(gpointer d);
static gboolean snap_shown = FALSE;
static gboolean snap_draw(GtkWidget *w, cairo_t *cr, gpointer d) {
    (void)w; (void)d;
    if (!snap_shown) {                                     /* the picture is on its way to the screen: the real row steps out a frame later (shorter overlap than any fixed delay) */
        snap_shown = TRUE;
        if (!row_dim && !a_hide_id) a_hide_id = g_timeout_add(20, a_hide, NULL);
    }
    if (snap_surf) { cairo_set_source_surface(cr, snap_surf, 0, 0); cairo_paint(cr); }
    return TRUE;
}

static gboolean a_hide(gpointer d) { (void)d; a_hide_id = 0; if (row) gtk_widget_set_opacity(row, 0.0); return G_SOURCE_REMOVE; }

static GtkWidget *stage_begin(gboolean card, GtkWidget *stage, int *mw, int *mh, int *x0, int *y0, int *rw, int *rh) {
    GdkDisplay *d = gdk_display_get_default();
    GdkWindow *gw = gtk_widget_get_window(win);
    GdkMonitor *m = gw ? gdk_display_get_monitor_at_window(d, gw) : NULL;
    if (!m) m = gdk_display_get_monitor(d, 0);
    GdkRectangle g = { 0, 0, 1920, 1080 };
    if (m) gdk_monitor_get_geometry(m, &g);
    *mw = g.width; *mh = g.height;
    row_dim = reveal_id != 0;                              /* the indicator is not visible right now (it is about to fade back in): the shape starts empty */
    if (reveal_id) { g_source_remove(reveal_id); reveal_id = 0; }
    if (dodge_id) { g_source_remove(dodge_id); dodge_id = 0; }
    gboolean was_dodged = dodged;
    if (was_dodged) {                                      /* it was stepping aside: back to its corner (its row is dimmed anyway) */
        dodged = FALSE;
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
        apply_margins();
    }
    gtk_widget_show(win);
    gtk_widget_set_opacity(row, row_dim ? 0.0 : 1.0);
    GtkAllocation ra;
    gtk_widget_get_allocation(row, &ra);
    int nat = 0, nath = 0;
    gtk_widget_get_preferred_width(row, NULL, &nat);
    gtk_widget_get_preferred_height(row, NULL, &nath);
    if (ra.width > 1 && ra.height > 1) { nat = ra.width; nath = ra.height; }
    *rw = nat; *rh = nath;
    int mr = gtk_layer_get_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT);
    *x0 = was_dodged ? (g.width - nat) / 2 : g.width - mr - nat;
    *y0 = gtk_layer_get_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP);
    expanded = TRUE;

    /* a picture of the indicator row, exactly as it looks now */
    if (snap_surf) { cairo_surface_destroy(snap_surf); snap_surf = NULL; }
    int sf = gtk_widget_get_scale_factor(win);
    snap_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, nat * sf, nath * sf);
    cairo_surface_set_device_scale(snap_surf, sf, sf);
    if (!row_dim && !(ra.width > 1 && gtk_widget_get_mapped(row))) row_dim = TRUE;   /* not on screen yet (the card opened at start-up): nothing to picture */
    if (!row_dim) {
        gtk_widget_size_allocate(row, &ra);                /* clears a pending relayout (text changed a moment ago), or drawing it complains */
        cairo_t *cr = cairo_create(snap_surf);
        cairo_translate(cr, -ra.x, -ra.y);
        gtk_widget_draw(row, cr);
        cairo_destroy(cr);
    }
    snap = gtk_drawing_area_new();
    gtk_widget_set_size_request(snap, nat, nath);
    g_signal_connect(snap, "draw", G_CALLBACK(snap_draw), NULL);
    gtk_fixed_put(GTK_FIXED(stage), snap, *x0, *y0);
    gtk_widget_show(snap);

    swin = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_widget_set_name(swin, card ? "dashboard" : "launcher");
    gtk_layer_init_for_window(GTK_WINDOW(swin));
    gtk_layer_set_layer(GTK_WINDOW(swin), card ? GTK_LAYER_SHELL_LAYER_BOTTOM : GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_namespace(GTK_WINDOW(swin), card ? "barless-card" : "barless-menu");
    gtk_layer_set_keyboard_mode(GTK_WINDOW(swin), card ? GTK_LAYER_SHELL_KEYBOARD_MODE_NONE : GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
    gtk_layer_set_anchor(GTK_WINDOW(swin), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(swin), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(swin), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(swin), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_exclusive_zone(GTK_WINDOW(swin), -1);
    GdkVisual *vis = gdk_screen_get_rgba_visual(gtk_widget_get_screen(swin));
    if (vis) gtk_widget_set_visual(swin, vis);
    gtk_widget_set_size_request(stage, g.width, g.height);
    gtk_container_add(GTK_CONTAINER(swin), stage);
    if (card) {                                            /* clicks only where the card is: indicator_card_input() */
        cairo_region_t *empty = cairo_region_create();
        gtk_widget_input_shape_combine_region(swin, empty);
        cairo_region_destroy(empty);
    }
    gtk_widget_realize(swin);
    gtk_widget_show(swin);

    set_input(FALSE);                                      /* the dimmed indicator takes no clicks meanwhile */
    if (a_hide_id) { g_source_remove(a_hide_id); a_hide_id = 0; }
    snap_shown = FALSE;
    return swin;
}
GtkWidget *indicator_overlay_begin(GtkWidget *stage, int *mw, int *mh, int *x0, int *y0, int *rw, int *rh) {
    return stage_begin(FALSE, stage, mw, mh, x0, y0, rw, rh);
}
/* the card as a child of the same screen-sized stage (bottom layer, no keyboard): its shape can then change freely.
 * The window takes clicks only where the card is: indicator_card_input(). */
GtkWidget *indicator_card_begin(GtkWidget *stage, int *mw, int *mh, int *x0, int *y0, int *rw, int *rh) {
    return stage_begin(TRUE, stage, mw, mh, x0, y0, rw, rh);
}
void indicator_card_input(int x, int y, int w, int h) {
    if (!swin) return;
    cairo_rectangle_int_t r = { x, y, MAX(1, w), MAX(1, h) };
    cairo_region_t *reg = cairo_region_create_rectangle(&r);
    gtk_widget_input_shape_combine_region(swin, reg);
    cairo_region_destroy(reg);
}
void indicator_overlay_name(void) { if (swin) gtk_widget_set_name(swin, "launcher"); }

void indicator_overlay_arrived(void) {                     /* the row reached the middle: it is replaced by the panel */
    if (swin) gtk_widget_set_name(swin, "launcher");
    if (snap) gtk_widget_hide(snap);
}

static gboolean drop_swin(gpointer w) {
    gtk_widget_destroy(GTK_WIDGET(w));
    if (snap_surf && !snap) { cairo_surface_destroy(snap_surf); snap_surf = NULL; }
    return G_SOURCE_REMOVE;
}

void indicator_overlay_end(GtkWidget *stage) {
    expanded = FALSE;
    if (a_hide_id) { g_source_remove(a_hide_id); a_hide_id = 0; }
    gboolean visible = !row_dim;
    if (visible) gtk_widget_set_opacity(row, 1.0);         /* identical to the picture that was on the shape: nothing changes on screen */
    if (swin && snap && visible) {                         /* the panel goes now; the picture stays a moment longer, so the screen is never without the indicator while the real row gets drawn */
        GtkWidget *hold = gtk_fixed_new();
        int hx = 0, hy = 0;
        gtk_container_child_get(GTK_CONTAINER(stage), snap, "x", &hx, "y", &hy, NULL);
        g_object_ref(snap);
        gtk_container_remove(GTK_CONTAINER(stage), snap);
        gtk_widget_destroy(stage);
        gtk_fixed_put(GTK_FIXED(hold), snap, hx, hy);
        g_object_unref(snap);
        gtk_container_add(GTK_CONTAINER(swin), hold);
        gtk_widget_show(hold);
        g_timeout_add(30, drop_swin, swin);
        swin = NULL; snap = NULL;
    } else if (swin) {
        gtk_widget_destroy(swin); swin = NULL; snap = NULL;
        if (snap_surf) { cairo_surface_destroy(snap_surf); snap_surf = NULL; }
    }
    set_input(TRUE);
    if (!visible) {                                        /* it was not showing when the stage opened: fade it in */
        gtk_widget_set_opacity(row, 0.0);
        reveal_t0 = g_get_monotonic_time() - (gint64)reveal_delay * 1000;
        if (!reveal_id) reveal_id = g_timeout_add(16, reveal_step, NULL);
    }
}

/* `barless --launcher` sends SIGUSR1 to the running instance; the pid lives in $XDG_RUNTIME_DIR/barless.pid */
static gboolean on_usr1(gpointer d) { (void)d; launcher_toggle(); return G_SOURCE_CONTINUE; }

char *barless_pidfile(void) {
    const char *rd = g_getenv("XDG_RUNTIME_DIR");
    return g_build_filename(rd && *rd ? rd : g_get_tmp_dir(), "barless.pid", NULL);
}

static gboolean quit_cb(gpointer d) {
    (void)d;
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

int indicator_run(void) {
    m_top = cfg_int("indicator", "margin_top", 6);
    m_right = cfg_int("indicator", "margin_right", 10);
    int interval = MAX(1, cfg_int("indicator", "interval", 5));
    int shift_every = cfg_int("indicator", "shift_every", 300);
    shift_px = cfg_int("indicator", "shift_px", 2);
    dodge_on = cfg_bool("indicator", "dodge", TRUE);
    dodge_ms = MAX(200, cfg_int("indicator", "dodge_ms", 1200));
    show_temp = cfg_bool("indicator", "show_temp", TRUE);
    show_watts = cfg_bool("indicator", "show_watts", TRUE);
    gboolean show_net = cfg_bool("indicator", "show_net", FALSE);
    {
        char *nm = cfg_str("indicator", "net_mode", "auto");
        net_mode = !g_ascii_strcasecmp(nm, "down") ? 1 : !g_ascii_strcasecmp(nm, "total") ? 2 : 0;
        g_free(nm);
    }
    int net_every = CLAMP(cfg_int("indicator", "net_interval", 2), 1, 10);
    {   /* battery_style: arrow (default, compact: the arrow carries the colour) | square | both */
        char *bs = cfg_str("indicator", "battery_style", "arrow");
        bat_square = !g_ascii_strcasecmp(bs, "square") || !g_ascii_strcasecmp(bs, "both");
        bat_arrow = g_ascii_strcasecmp(bs, "square") != 0;
        g_free(bs);
    }
    bat_mid = cfg_int("indicator", "battery_mid", 50);
    bat_low = cfg_int("indicator", "battery_low", 20);
    temp_warm = cfg_int("indicator", "temp_warm", 65);
    temp_hot = cfg_int("indicator", "temp_hot", 85);
    track_alpha = cfg_dbl("indicator", "track_alpha", 0.25);
    radius = cfg_int("indicator", "radius", 0);
    reveal_delay = MAX(0, cfg_int("indicator", "reveal_delay_ms", 250));
    reveal_ms = MAX(0, cfg_int("indicator", "reveal_ms", 150));

    bat_col_ok = cfg_str("indicator", "battery_color_ok", "#4f7a52");
    bat_col_mid = cfg_str("indicator", "battery_color_mid", "#8f7a3a");
    bat_col_low = cfg_str("indicator", "battery_color_low", "#a55555");

    /* Background transparency, color, and battery colors from config */
    {
        char *bg = cfg_str("indicator", "bg", NULL);
        if (!bg) bg = cfg_str("indicator", "background", NULL);
        double bg_alpha = cfg_dbl("indicator", "bg_alpha", -1.0);
        int rad = cfg_int("indicator", "radius", 0);

        char css_str[1024];
        css_str[0] = '\0';

        if (bg && *bg && g_ascii_strcasecmp(bg, "transparent") != 0) {
            if (bg_alpha >= 0.0) {
                snprintf(css_str, sizeof css_str,
                    "window#indicator { background-color: transparent; }\n"
                    "#indicator box { background-color: alpha(%s, %.2f); border-radius: %dpx; }\n",
                    bg, bg_alpha, rad);
            } else {
                snprintf(css_str, sizeof css_str,
                    "window#indicator { background-color: transparent; }\n"
                    "#indicator box { background-color: %s; border-radius: %dpx; }\n",
                    bg, rad);
            }
        } else if (bg_alpha > 0.0) {
            snprintf(css_str, sizeof css_str,
                "window#indicator { background-color: transparent; }\n"
                "#indicator box { background-color: alpha(@background, %.2f); border-radius: %dpx; }\n",
                bg_alpha, rad);
        } else if (rad > 0) {
            snprintf(css_str, sizeof css_str,
                "window#indicator { background-color: transparent; }\n"
                "#indicator box { border-radius: %dpx; }\n", rad);
        }
        g_free(bg);

        if (css_str[0]) {   /* config bg_alpha / radius: below style.css, so a rule in style.css (border-radius, background) wins */
            GtkCssProvider *gp = gtk_css_provider_new();
            gtk_css_provider_load_from_data(gp, css_str, -1, NULL);
            gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(gp),
                                                      GTK_STYLE_PROVIDER_PRIORITY_USER - 1);
            css_str[0] = '\0';
        }

        /* Battery color CSS override so both box (#battery) and arrow (#arrow) respect colors */
        char bat_css[512];
        snprintf(bat_css, sizeof bat_css,
            "#arrow, #indicator #arrow, #arrow.ok, #indicator #arrow.ok, #battery, #battery.ok { color: %s; }\n"
            "#arrow.mid, #indicator #arrow.mid, #battery.mid { color: %s; }\n"
            "#arrow.low, #indicator #arrow.low, #battery.low { color: %s; }\n",
            bat_col_ok, bat_col_mid, bat_col_low);
        g_strlcat(css_str, bat_css, sizeof(css_str));

        GtkCssProvider *bp = gtk_css_provider_new();
        gtk_css_provider_load_from_data(bp, css_str, -1, NULL);
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(bp),
                                                  GTK_STYLE_PROVIDER_PRIORITY_USER + 50);
    }


    win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_widget_set_name(win, "indicator");
    gtk_layer_init_for_window(GTK_WINDOW(win));
    gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_namespace(GTK_WINDOW(win), "barless-indicator");
    gtk_layer_set_keyboard_mode(GTK_WINDOW(win), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    apply_margins();

    GdkVisual *vis = gdk_screen_get_rgba_visual(gtk_widget_get_screen(win));
    if (vis) gtk_widget_set_visual(win, vis);

    row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    time_l = gtk_label_new("--:--");   gtk_widget_set_name(time_l, "time");
    temp_l = gtk_label_new("");        gtk_widget_set_name(temp_l, "temp");
    /* a (childless) GtkBox, not a drawing area: boxes honour CSS min-width/min-height,
     * so the square's size is editable in style.css. We paint the square ourselves. */
    bat_da = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);   gtk_widget_set_name(bat_da, "battery");
    arrow_l = gtk_label_new("");       gtk_widget_set_name(arrow_l, "arrow");
    watts_l = gtk_label_new("");       gtk_widget_set_name(watts_l, "watts");
    gtk_widget_set_valign(bat_da, GTK_ALIGN_CENTER);
    gtk_widget_set_no_show_all(temp_l, TRUE);
    gtk_widget_set_no_show_all(bat_da, TRUE);
    gtk_widget_set_no_show_all(arrow_l, TRUE);
    gtk_widget_set_no_show_all(watts_l, TRUE);
    g_signal_connect_after(bat_da, "draw", G_CALLBACK(bat_draw), NULL);
    gtk_box_pack_start(GTK_BOX(row), time_l, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), temp_l, FALSE, FALSE, 0);
    net_da = gtk_drawing_area_new();                        /* #net, .up when it shows the upload */
    gtk_widget_set_name(net_da, "net");
    gtk_widget_set_no_show_all(net_da, TRUE);
    g_signal_connect(net_da, "draw", G_CALLBACK(net_draw), NULL);
    gtk_box_pack_start(GTK_BOX(row), net_da, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), bat_da, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), arrow_l, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), watts_l, FALSE, FALSE, 0);
    gtk_widget_set_halign(row, GTK_ALIGN_END);      /* never stretch over the wide card-sized window while it shrinks back */
    gtk_widget_set_valign(row, GTK_ALIGN_START);
    root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(root), row, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(win), root);
    {   /* `#indicator box { ... }` in style.css would also paint this plain wrapper (it covers the screen while the launcher is open) */
        GtkCssProvider *rp = gtk_css_provider_new();
        gtk_css_provider_load_from_data(rp, "box { background-color: transparent; background-image: none; border: none; padding: 0; margin: 0; }", -1, NULL);
        gtk_style_context_add_provider(gtk_widget_get_style_context(root), GTK_STYLE_PROVIDER(rp), GTK_STYLE_PROVIDER_PRIORITY_USER + 100);
        g_object_unref(rp);
    }

    gtk_widget_add_events(win, GDK_ENTER_NOTIFY_MASK);
    g_signal_connect(win, "enter-notify-event", G_CALLBACK(on_enter), NULL);

    gtk_widget_show_all(win);
    gtk_widget_set_visible(time_l, TRUE);
    update_clock();
    sensor_tick(NULL);
    clock_tick(NULL);
    g_timeout_add_seconds(interval, sensor_tick, NULL);
    if (show_net) {
        {   /* default look: the colour of the clock, 5px beside it. style.css wins: #net { color: ...; margin: ...; font-size: ... }  #net.up { ... } */
            GdkRGBA c;
            GtkStyleContext *tc = gtk_widget_get_style_context(time_l);
            gtk_style_context_get_color(tc, GTK_STATE_FLAG_NORMAL, &c);
            char css[200];
            g_snprintf(css, sizeof css, "#net { color: rgba(%d,%d,%d,%.2f); margin: 0 5px; }",
                       (int)(c.red * 255), (int)(c.green * 255), (int)(c.blue * 255), c.alpha);
            GtkCssProvider *np = gtk_css_provider_new();
            gtk_css_provider_load_from_data(np, css, -1, NULL);
            gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(np), GTK_STYLE_PROVIDER_PRIORITY_USER - 2);
            g_object_unref(np);
            PangoLayout *pl = net_layout(net_da, "0.00", NET_SC_VAL);   /* width of four digits in the indicator font */
            int pw = 0, ph = 0;
            pango_layout_get_pixel_size(pl, &pw, &ph);
            g_object_unref(pl);
            gtk_widget_set_size_request(net_da, pw + 2, 1);   /* height: whatever the row gives it */
        }
        gtk_widget_show(net_da);
        net_tick(NULL);                                       /* first call only primes the counters */
        g_timeout_add_seconds(net_every, net_tick, NULL);
    }
    if (shift_every > 0 && shift_px > 0) g_timeout_add_seconds(shift_every, shift_tick, NULL);

    /* the card (and the tray watcher, so tray apps keep a stable owner) lives in this one process */
    card_init();

    if (demo) card_open();
    else if (cfg_bool("dashboard", "auto", TRUE)) hypr_watch_start();

    g_unix_signal_add(SIGTERM, quit_cb, NULL);
    g_unix_signal_add(SIGINT, quit_cb, NULL);
    g_unix_signal_add(SIGUSR1, on_usr1, NULL);
    char *pf = barless_pidfile(), *pid = g_strdup_printf("%d\n", (int)getpid());
    g_file_set_contents(pf, pid, -1, NULL);
    g_free(pid);
    gtk_main();
    unlink(pf);
    g_free(pf);
    return 0;
}
