#include "candidate-popup.h"

#include <gtk/gtk.h>

struct _CandidatePopup {
    GtkWidget *window;
    GtkWidget *normal_row;
    GtkWidget *ai_row;
    GtkCssProvider *style;
    GdkRectangle cursor;
    gulong composited_changed;
    void (*select)(gboolean ai, guint index, gpointer data);
    gpointer data;
};

typedef struct {
    CandidatePopup *popup;
    gboolean ai;
    guint index;
} CandidateAction;

static void update_window_shape(CandidatePopup *popup)
{
    GdkWindow *window = gtk_widget_get_window(popup->window);
    if (!window)
        return;
    GdkScreen *screen = gtk_widget_get_screen(popup->window);
    if (gdk_screen_is_composited(screen) &&
        gdk_window_get_visual(window) == gdk_screen_get_rgba_visual(screen)) {
        gdk_window_shape_combine_region(window, NULL, 0, 0);
        return;
    }

    /* Without a compositor, clip away the rounded corners in the X window
     * itself so its opaque backing surface cannot show through as black. */
    gint width = gtk_widget_get_allocated_width(popup->window);
    gint height = gtk_widget_get_allocated_height(popup->window);
    if (width <= 0 || height <= 0)
        return;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_A8, width, height);
    cairo_t *cr = cairo_create(surface);
    gdouble radius = MIN(7.0, MIN(width, height) / 2.0);
    cairo_new_sub_path(cr);
    cairo_arc(cr, width - radius, radius, radius, -G_PI_2, 0);
    cairo_arc(cr, width - radius, height - radius, radius, 0, G_PI_2);
    cairo_arc(cr, radius, height - radius, radius, G_PI_2, G_PI);
    cairo_arc(cr, radius, radius, radius, G_PI, 3 * G_PI_2);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 1);
    cairo_fill(cr);
    cairo_region_t *shape = gdk_cairo_region_create_from_surface(surface);
    gdk_window_shape_combine_region(window, shape, 0, 0);
    cairo_region_destroy(shape);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
}

static void size_allocated(GtkWidget *widget, GtkAllocation *allocation, gpointer data)
{
    (void)widget;
    (void)allocation;
    update_window_shape(data);
}

static void composited_changed(GdkScreen *screen, gpointer data)
{
    (void)screen;
    CandidatePopup *popup = data;
    update_window_shape(popup);
    gtk_widget_queue_draw(popup->window);
}

static gboolean draw_background(GtkWidget *widget, cairo_t *cr, gpointer data)
{
    (void)data;
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    GdkScreen *screen = gtk_widget_get_screen(widget);
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    if (gdk_screen_is_composited(screen) &&
        gtk_widget_get_visual(widget) == gdk_screen_get_rgba_visual(screen)) {
        cairo_set_source_rgba(cr, 0, 0, 0, 0);
    } else {
        GdkRGBA *background = NULL;
        gtk_style_context_get(style, gtk_style_context_get_state(style),
                              "background-color", &background, NULL);
        gdk_cairo_set_source_rgba(cr, background);
        gdk_rgba_free(background);
    }
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    gint width = gtk_widget_get_allocated_width(widget);
    gint height = gtk_widget_get_allocated_height(widget);
    gtk_render_background(style, cr, 0, 0, width, height);
    gtk_render_frame(style, cr, 0, 0, width, height);
    cairo_restore(cr);
    return FALSE; /* Let GtkContainer draw the candidate buttons and labels. */
}

static void action_free(gpointer data, GClosure *closure)
{
    (void)closure;
    g_free(data);
}

static void selected(GtkButton *button, gpointer data)
{
    (void)button;
    CandidateAction *action = data;
    /* The callback can hide or destroy this popup. */
    CandidatePopup *popup = action->popup;
    if (popup->select)
        popup->select(action->ai, action->index, popup->data);
}

static GdkRectangle workarea(CandidatePopup *popup)
{
    GdkRectangle area = {0, 0, 1024, 768};
    GdkDisplay *display = gtk_widget_get_display(popup->window);
    GdkMonitor *monitor = gdk_display_get_monitor_at_point(
        display, popup->cursor.x, popup->cursor.y);
    if (monitor)
        gdk_monitor_get_workarea(monitor, &area);
    return area;
}

static void position_popup(CandidatePopup *popup)
{
    GdkRectangle area = workarea(popup);
    GtkRequisition minimum, natural;
    gtk_widget_get_preferred_size(popup->window, &minimum, &natural);
    gint popup_width = MIN(natural.width, MAX(1, area.width - 16));
    gint popup_height = natural.height;
    gint x = CLAMP(popup->cursor.x, area.x + 8,
                   MAX(area.x + 8, area.x + area.width - popup_width - 8));
    gint y = popup->cursor.y + MAX(0, popup->cursor.height) + 6;
    if (y + popup_height > area.y + area.height - 8)
        y = popup->cursor.y - popup_height - 6;
    y = CLAMP(y, area.y + 8, MAX(area.y + 8, area.y + area.height - popup_height - 8));
    gtk_window_move(GTK_WINDOW(popup->window), x, y);
    gtk_window_resize(GTK_WINDOW(popup->window), popup_width, popup_height);
}

static void row_clear(GtkWidget *row)
{
    GList *children = gtk_container_get_children(GTK_CONTAINER(row));
    for (GList *item = children; item; item = item->next)
        gtk_widget_destroy(GTK_WIDGET(item->data));
    g_list_free(children);
}

static void add_tag(GtkWidget *row, const gchar *text, const gchar *style)
{
    GtkWidget *label = gtk_label_new(text);
    gtk_style_context_add_class(gtk_widget_get_style_context(label), style);
    gtk_box_pack_start(GTK_BOX(row), label, FALSE, FALSE, 3);
}

static GtkWidget *add_button(CandidatePopup *popup, GtkWidget *row,
                             gboolean ai, guint index, const gchar *text,
                             guint max_chars, gboolean highlighted)
{
    GtkWidget *button = gtk_button_new();
    gboolean correction = !ai && g_str_has_suffix(text, "〔纠错〕");
    if (correction)
        max_chars = MAX(max_chars, 16u);
    gtk_widget_set_can_focus(button, FALSE);
    gtk_widget_set_focus_on_click(button, FALSE);
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(label), MAX(1, (gint)max_chars));
    gtk_label_set_xalign(GTK_LABEL(label), 0.0);
    gtk_container_add(GTK_CONTAINER(button), label);
    gtk_widget_set_tooltip_text(button, text);
    if (highlighted)
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "chosen");
    if (ai)
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "prediction");
    if (correction)
        gtk_style_context_add_class(gtk_widget_get_style_context(button), "correction");
    CandidateAction *action = g_new0(CandidateAction, 1);
    action->popup = popup;
    action->ai = ai;
    action->index = index;
    g_signal_connect_data(button, "clicked", G_CALLBACK(selected), action,
                          action_free, 0);
    gtk_box_pack_start(GTK_BOX(row), button, FALSE, TRUE, 0);
    return button;
}

CandidatePopup *candidate_popup_new(void (*select)(gboolean, guint, gpointer), gpointer data)
{
    if (!gdk_display_get_default())
        return NULL;
    CandidatePopup *popup = g_new0(CandidatePopup, 1);
    popup->select = select;
    popup->data = data;
    popup->window = gtk_window_new(GTK_WINDOW_POPUP);
    GdkScreen *screen = gtk_widget_get_screen(popup->window);
    GdkVisual *visual = gdk_screen_get_rgba_visual(screen);
    if (visual)
        gtk_widget_set_visual(popup->window, visual);
    gtk_widget_set_app_paintable(popup->window, TRUE);
    g_signal_connect(popup->window, "draw", G_CALLBACK(draw_background), NULL);
    g_signal_connect(popup->window, "size-allocate", G_CALLBACK(size_allocated), popup);
    popup->composited_changed = g_signal_connect(screen, "composited-changed",
                                                 G_CALLBACK(composited_changed), popup);
    gtk_widget_set_name(popup->window, "agent-ime-candidates");
    gtk_window_set_type_hint(GTK_WINDOW(popup->window), GDK_WINDOW_TYPE_HINT_COMBO);
    gtk_window_set_accept_focus(GTK_WINDOW(popup->window), FALSE);
    gtk_window_set_focus_on_map(GTK_WINDOW(popup->window), FALSE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(popup->window), TRUE);
    gtk_window_set_skip_pager_hint(GTK_WINDOW(popup->window), TRUE);
    gtk_window_set_decorated(GTK_WINDOW(popup->window), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(popup->window), FALSE);
    gtk_window_set_keep_above(GTK_WINDOW(popup->window), TRUE);
    gtk_container_set_border_width(GTK_CONTAINER(popup->window), 5);

    GtkWidget *rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_container_add(GTK_CONTAINER(popup->window), rows);
    popup->normal_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    popup->ai_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_style_context_add_class(gtk_widget_get_style_context(popup->ai_row), "ai-row");
    gtk_widget_set_size_request(popup->normal_row, -1, 32);
    gtk_widget_set_size_request(popup->ai_row, -1, 35);
    gtk_box_pack_start(GTK_BOX(rows), popup->normal_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rows), popup->ai_row, FALSE, FALSE, 0);

    popup->style = gtk_css_provider_new();
    gtk_css_provider_load_from_data(popup->style,
        "#agent-ime-candidates { background: #ffffff; border: 1px solid #cbd5e1;"
        " color: #1f2937; border-radius: 7px; font-size: 16px; }"
        "#agent-ime-candidates button { background: transparent; color: #1f2937;"
        " border: 0; box-shadow: none; padding: 5px 7px; min-height: 22px;"
        " min-width: 0; border-radius: 4px; }"
        "#agent-ime-candidates button:hover { background: #f1f5f9; }"
        "#agent-ime-candidates button.chosen { background: #dbeafe; color: #1d4ed8; }"
        "#agent-ime-candidates .ai-row { border-top: 1px solid #e2e8f0; padding-top: 3px; }"
        "#agent-ime-candidates .row-tag { color: #64748b; font-size: 12px; }"
        "#agent-ime-candidates .ai-tag { color: #2563eb; font-size: 12px; font-weight: bold; }"
        "#agent-ime-candidates .prediction { color: #1d4ed8; }"
        "#agent-ime-candidates .correction { color: #0369a1; }"
        "#agent-ime-candidates .ai-status { color: #64748b; font-size: 14px; padding: 5px 7px; }",
        -1, NULL);
    gtk_style_context_add_provider_for_screen(gtk_widget_get_screen(popup->window),
        GTK_STYLE_PROVIDER(popup->style), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    return popup;
}

void candidate_popup_update(CandidatePopup *popup,
                            const gchar *const *normal,
                            const gchar *const *labels,
                            guint count,
                            guint highlighted,
                            const gchar *const *predictions,
                            guint prediction_count,
                            const gchar *status,
                            gboolean can_page_up,
                            gboolean can_page_down)
{
    if (!popup)
        return;
    row_clear(popup->normal_row);
    row_clear(popup->ai_row);
    gtk_widget_set_no_show_all(popup->normal_row, count == 0);
    if (!count)
        gtk_widget_hide(popup->normal_row);
    GdkRectangle area = workarea(popup);
    guint usable = MAX(160, area.width - 120);
    gint per_candidate = usable / MAX(1u, count);
    guint normal_chars = CLAMP((per_candidate - 22) / 16, 1, 20);
    guint prediction_chars = CLAMP((gint)(usable / MAX(1u, MIN(prediction_count, 3u))) / 16 - 2,
                                   1, 30);
    if (count)
        add_tag(popup->normal_row, "候选", "row-tag");
    for (guint i = 0; i < count; i++) {
        g_autofree gchar *text = g_strdup_printf("%s %s", labels && labels[i] ? labels[i] : "",
                                                normal && normal[i] ? normal[i] : "");
        add_button(popup, popup->normal_row, FALSE, i, text, normal_chars, i == highlighted);
    }
    if (can_page_up)
        add_button(popup, popup->normal_row, FALSE, G_MAXUINT - 1, "‹", 1, FALSE);
    if (can_page_down)
        add_button(popup, popup->normal_row, FALSE, G_MAXUINT, "›", 1, FALSE);
    add_tag(popup->ai_row, "AI", "ai-tag");
    for (guint i = 0; i < MIN(prediction_count, 3u); i++) {
        g_autofree gchar *text = i == 0
            ? g_strdup_printf("Tab  %s", predictions[i])
            : g_strdup_printf("Alt+%u  %s", i + 1, predictions[i]);
        add_button(popup, popup->ai_row, TRUE, i, text, prediction_chars, FALSE);
    }
    if (!prediction_count) {
        GtkWidget *label = gtk_label_new(status && *status ? status : "等待输入…");
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(label), MAX(10, (gint)usable / 16));
        gtk_label_set_xalign(GTK_LABEL(label), 0.0);
        gtk_style_context_add_class(gtk_widget_get_style_context(label), "ai-status");
        gtk_box_pack_start(GTK_BOX(popup->ai_row), label, FALSE, FALSE, 0);
    }
    gtk_widget_show_all(popup->window);
    update_window_shape(popup);
    position_popup(popup);
}

void candidate_popup_move(CandidatePopup *popup, gint x, gint y, gint width, gint height)
{
    if (!popup)
        return;
    /* IBus uses X11 device pixels; GTK positions and monitor workareas use
     * logical pixels. In a scaled GNOME session these differ even when
     * GDK_SCALE is unset (the desktop supplies the scale through XSettings). */
    GdkWindow *root = gdk_screen_get_root_window(gtk_widget_get_screen(popup->window));
    gint scale = MAX(1, gdk_window_get_scale_factor(root));
    popup->cursor = (GdkRectangle){x / scale, y / scale,
        MAX(0, (width + scale - 1) / scale), MAX(0, (height + scale - 1) / scale)};
    if (gtk_widget_get_visible(popup->window))
        position_popup(popup);
}

void candidate_popup_hide(CandidatePopup *popup)
{
    if (popup)
        gtk_widget_hide(popup->window);
}

void candidate_popup_free(CandidatePopup *popup)
{
    if (!popup)
        return;
    g_signal_handler_disconnect(gtk_widget_get_screen(popup->window), popup->composited_changed);
    gtk_style_context_remove_provider_for_screen(gtk_widget_get_screen(popup->window),
        GTK_STYLE_PROVIDER(popup->style));
    gtk_widget_destroy(popup->window);
    g_object_unref(popup->style);
    g_free(popup);
}
