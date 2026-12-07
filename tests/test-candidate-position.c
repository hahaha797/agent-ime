#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdlib.h>

#include "candidate-popup.h"

/* Run under Xvfb at both GDK_SCALE=1 and GDK_SCALE=2. The engine supplies
 * device-pixel caret rectangles; these checks use GTK logical coordinates. */

static void drain_events(void)
{
    gint64 deadline = g_get_monotonic_time() + 100 * G_TIME_SPAN_MILLISECOND;
    do {
        while (gtk_events_pending())
            gtk_main_iteration();
        g_usleep(1000);
    } while (g_get_monotonic_time() < deadline);
}

static GtkWidget *popup_window(void)
{
    GList *windows = gtk_window_list_toplevels();
    GtkWidget *found = NULL;
    for (GList *node = windows; node; node = node->next) {
        if (g_strcmp0(gtk_widget_get_name(node->data), "agent-ime-candidates") == 0)
            found = node->data;
    }
    g_list_free(windows);
    g_assert_nonnull(found);
    return found;
}

static GtkWidget *nth_child(GtkWidget *container, guint index)
{
    GList *children = gtk_container_get_children(GTK_CONTAINER(container));
    GtkWidget *child = g_list_nth_data(children, index);
    g_list_free(children);
    return child;
}

static void assert_not_focusable(GtkWidget *widget)
{
    g_assert_false(gtk_widget_get_can_focus(widget));
    if (GTK_IS_BUTTON(widget))
        g_assert_false(gtk_widget_get_focus_on_click(widget));
    if (GTK_IS_CONTAINER(widget)) {
        GList *children = gtk_container_get_children(GTK_CONTAINER(widget));
        for (GList *node = children; node; node = node->next)
            assert_not_focusable(node->data);
        g_list_free(children);
    }
}

static void assert_two_rows(GtkWidget *window)
{
    GtkWidget *rows = gtk_bin_get_child(GTK_BIN(window));
    g_assert_true(GTK_IS_BOX(rows));
    g_assert_cmpint(gtk_orientable_get_orientation(GTK_ORIENTABLE(rows)), ==,
                    GTK_ORIENTATION_VERTICAL);
    GtkWidget *normal = nth_child(rows, 0);
    GtkWidget *ai = nth_child(rows, 1);
    g_assert_nonnull(normal);
    g_assert_nonnull(ai);
    g_assert_null(nth_child(rows, 2));
    g_assert_true(gtk_widget_get_mapped(normal));
    g_assert_true(gtk_widget_get_mapped(ai));
    g_assert_cmpint(gtk_orientable_get_orientation(GTK_ORIENTABLE(normal)), ==,
                    GTK_ORIENTATION_HORIZONTAL);
    g_assert_cmpint(gtk_orientable_get_orientation(GTK_ORIENTABLE(ai)), ==,
                    GTK_ORIENTATION_HORIZONTAL);
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(nth_child(normal, 0))), ==, "候选");
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(nth_child(ai, 0))), ==, "AI");
    GtkAllocation normal_bounds, ai_bounds;
    gtk_widget_get_allocation(normal, &normal_bounds);
    gtk_widget_get_allocation(ai, &ai_bounds);
    g_assert_cmpint(ai_bounds.y, >=, normal_bounds.y + normal_bounds.height);
    g_assert_false(gtk_window_get_accept_focus(GTK_WINDOW(window)));
    g_assert_false(gtk_window_get_focus_on_map(GTK_WINDOW(window)));
    assert_not_focusable(window);
}

static GdkRectangle device_rectangle(GtkWidget *window)
{
    GdkWindow *gdk_window = gtk_widget_get_window(window);
    Display *display = GDK_WINDOW_XDISPLAY(gdk_window);
    Window xid = GDK_WINDOW_XID(gdk_window), child;
    XWindowAttributes attributes;
    GdkRectangle rectangle;
    XSync(display, False);
    g_assert_true(XGetWindowAttributes(display, xid, &attributes));
    g_assert_true(XTranslateCoordinates(display, xid, attributes.root, 0, 0,
                                        &rectangle.x, &rectangle.y, &child));
    rectangle.width = attributes.width;
    rectangle.height = attributes.height;
    return rectangle;
}

static gint root_scale(GtkWidget *window)
{
    return gdk_window_get_scale_factor(
        gdk_screen_get_root_window(gtk_widget_get_screen(window)));
}

typedef struct { guint red, green, blue; } Pixel;

static guint channel(unsigned long pixel, unsigned long mask)
{
    guint shift = 0;
    while (((mask >> shift) & 1) == 0)
        shift++;
    return ((pixel & mask) >> shift) * 255 / (mask >> shift);
}

static Pixel image_pixel(XImage *image, gint x, gint y)
{
    unsigned long pixel = XGetPixel(image, x, y);
    return (Pixel){channel(pixel, image->red_mask), channel(pixel, image->green_mask),
                   channel(pixel, image->blue_mask)};
}

static Pixel root_pixel(GtkWidget *widget, gint x, gint y)
{
    GdkWindow *window = gtk_widget_get_window(widget);
    Display *display = GDK_WINDOW_XDISPLAY(window);
    XSync(display, False);
    XImage *image = XGetImage(display, DefaultRootWindow(display), x, y, 1, 1,
                              AllPlanes, ZPixmap);
    g_assert_nonnull(image);
    Pixel pixel = image_pixel(image, 0, 0);
    XDestroyImage(image);
    return pixel;
}

static void assert_rounded_background(GtkWidget *window, Pixel background)
{
    /* Read the actual screen, not the popup pixmap: excluded corner pixels
     * must reveal the solid host window underneath, even without a compositor. */
    g_assert_false(gdk_screen_is_composited(gtk_widget_get_screen(window)));
    GdkRectangle rectangle = device_rectangle(window);
    GdkWindow *gdk_window = gtk_widget_get_window(window);
    Display *display = GDK_WINDOW_XDISPLAY(gdk_window);
    XSync(display, False);
    XImage *image = XGetImage(display, DefaultRootWindow(display), rectangle.x, rectangle.y,
                              rectangle.width, rectangle.height, AllPlanes, ZPixmap);
    g_assert_nonnull(image);
    const gint corners[][2] = {
        {1, 1}, {rectangle.width - 2, 1},
        {1, rectangle.height - 2}, {rectangle.width - 2, rectangle.height - 2},
    };
    g_assert_cmpuint(background.green, >, 60);
    for (guint i = 0; i < G_N_ELEMENTS(corners); i++) {
        Pixel actual = image_pixel(image, corners[i][0], corners[i][1]);
        g_test_message("corner %u: #%02x%02x%02x, underlying host: #%02x%02x%02x", i,
                       actual.red, actual.green, actual.blue,
                       background.red, background.green, background.blue);
        g_assert_cmpuint(actual.red, ==, background.red);
        g_assert_cmpuint(actual.green, ==, background.green);
        g_assert_cmpuint(actual.blue, ==, background.blue);
    }
    /* Blank top-center padding belongs to the white popup surface. */
    Pixel surface = image_pixel(image, rectangle.width / 2, 3 * root_scale(window));
    g_assert_cmpuint(surface.red, >=, 250);
    g_assert_cmpuint(surface.green, >=, 250);
    g_assert_cmpuint(surface.blue, >=, 250);
    /* The top border stays visible between the white surface and green host. */
    Pixel border = image_pixel(image, rectangle.width / 2, 0);
    g_test_message("white surface: #%02x%02x%02x, border: #%02x%02x%02x",
                   surface.red, surface.green, surface.blue,
                   border.red, border.green, border.blue);
    g_assert_cmpuint(border.red, >, 140);
    g_assert_cmpuint(border.red, <, 250);
    g_assert_cmpuint(border.green, >, 140);
    g_assert_cmpuint(border.blue, >, 140);
    XDestroyImage(image);
}

static void assert_inside_workarea(GtkWidget *window, const GdkRectangle *area)
{
    GdkRectangle actual = device_rectangle(window);
    gint scale = root_scale(window);
    g_assert_cmpint(actual.x, >=, area->x * scale);
    g_assert_cmpint(actual.y, >=, area->y * scale);
    g_assert_cmpint(actual.x + actual.width, <=, (area->x + area->width) * scale);
    g_assert_cmpint(actual.y + actual.height, <=, (area->y + area->height) * scale);
}

static void assert_below_caret(GtkWidget *window, const GdkRectangle *caret)
{
    GdkRectangle actual = device_rectangle(window);
    gint scale = root_scale(window);
    gint gap = actual.y - (caret->y + caret->height) * scale;
    g_test_message("device caret=(%d,%d %dx%d), popup=(%d,%d), gap=%d device pixels",
                   caret->x * scale, caret->y * scale, caret->width * scale,
                   caret->height * scale, actual.x, actual.y, gap);
    /* At scale 2, the old unconverted device coordinates fail these checks. */
    g_assert_cmpint(ABS(actual.x - caret->x * scale), <=, scale);
    g_assert_cmpint(gap, >=, 0);
    g_assert_cmpint(gap, <=, 8 * scale);
}

static void move_device_caret(CandidatePopup *popup, const GdkRectangle *caret, gint scale)
{
    candidate_popup_move(popup, caret->x * scale, caret->y * scale,
                          caret->width * scale, caret->height * scale);
    drain_events();
}

static void test_position_and_rows(void)
{
    GdkDisplay *display = gdk_display_get_default();
    GdkWindow *root = gdk_screen_get_root_window(gdk_screen_get_default());
    gint scale = gdk_window_get_scale_factor(root);
    const gchar *requested = g_getenv("GDK_SCALE");
    g_assert_nonnull(requested);
    g_assert_cmpint(scale, ==, atoi(requested));
    g_assert_true(scale == 1 || scale == 2);
    GdkRectangle area;
    gdk_monitor_get_workarea(gdk_display_get_primary_monitor(display), &area);
    g_test_message("scale=%d, logical workarea=%dx%d", scale, area.width, area.height);

    GtkWidget *host = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_widget_set_name(host, "candidate-test-host");
    gtk_window_set_decorated(GTK_WINDOW(host), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(host), area.width, area.height);
    gtk_window_move(GTK_WINDOW(host), area.x, area.y);
    GtkCssProvider *host_style = gtk_css_provider_new();
    gtk_css_provider_load_from_data(host_style,
        "#candidate-test-host { background-color: #70b78b; }", -1, NULL);
    gtk_style_context_add_provider(gtk_widget_get_style_context(host),
        GTK_STYLE_PROVIDER(host_style), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    GtkWidget *fixed = gtk_fixed_new();
    GtkWidget *entry = gtk_entry_new();
    gtk_container_add(GTK_CONTAINER(host), fixed);
    gtk_fixed_put(GTK_FIXED(fixed), entry, 20, 20);
    gtk_widget_show_all(host);
    gtk_widget_grab_focus(entry);
    gdk_window_focus(gtk_widget_get_window(host), GDK_CURRENT_TIME);
    drain_events();
    g_assert_true(gtk_window_has_toplevel_focus(GTK_WINDOW(host)));
    Pixel background = root_pixel(host, (area.x + 120) * scale, (area.y + 130) * scale);
    g_assert_cmpuint(background.red, ==, 0x70);
    g_assert_cmpuint(background.green, ==, 0xb7);
    g_assert_cmpuint(background.blue, ==, 0x8b);

    CandidatePopup *popup = candidate_popup_new(NULL, NULL);
    g_assert_nonnull(popup);
    const gchar *normal[] = {"你好", "你号", "拟好"};
    const gchar *labels[] = {"1", "2", "3"};
    const gchar *predictions[] = {"你好，最近怎么样？", "你好，很高兴认识你。"};
    GdkRectangle caret = {area.x + 120, area.y + 100, 1, 24};
    move_device_caret(popup, &caret, scale);
    candidate_popup_update(popup, normal, labels, 3, 0, predictions, 2, NULL, FALSE, TRUE);
    drain_events();
    GtkWidget *window = popup_window();
    assert_two_rows(window);
    assert_below_caret(window, &caret);
    assert_inside_workarea(window, &area);
    assert_rounded_background(window, background);
    g_assert_true(gtk_window_has_toplevel_focus(GTK_WINDOW(host)));
    g_assert_true(gtk_widget_has_focus(entry));

    /* An already visible popup follows subsequent cursor location updates. */
    caret.x += 75;
    caret.y += 65;
    move_device_caret(popup, &caret, scale);
    assert_below_caret(window, &caret);
    assert_inside_workarea(window, &area);
    assert_rounded_background(window, background);

    /* At the bottom-right edge it flips above and clamps horizontally. */
    caret = (GdkRectangle){area.x + area.width - 2, area.y + area.height - 14, 1, 10};
    move_device_caret(popup, &caret, scale);
    GdkRectangle actual = device_rectangle(window);
    gint gap = caret.y * scale - (actual.y + actual.height);
    g_test_message("bottom edge: device popup=(%d,%d %dx%d), above gap=%d device pixels",
                   actual.x, actual.y, actual.width, actual.height, gap);
    g_assert_cmpint(gap, >=, 0);
    g_assert_cmpint(gap, <=, 8 * scale);
    assert_inside_workarea(window, &area);
    g_assert_true(gtk_window_has_toplevel_focus(GTK_WINDOW(host)));
    g_assert_true(gtk_widget_has_focus(entry));

    /* Off-screen and negative rectangles still keep the popup on screen. */
    caret = (GdkRectangle){area.x - 40, area.y - 30, 1, 24};
    move_device_caret(popup, &caret, scale);
    assert_inside_workarea(window, &area);
    candidate_popup_update(popup, normal, labels, 3, 1, NULL, 0,
                            "AI 预测已关闭", FALSE, FALSE);
    drain_events();
    assert_two_rows(window);
    assert_inside_workarea(window, &area);

    /* A continuation can appear by itself after the previous suggestion is committed. */
    const gchar *continuation[] = {"交付时间。"};
    candidate_popup_update(popup, NULL, NULL, 0, G_MAXUINT, continuation, 1, NULL, FALSE, FALSE);
    drain_events();
    GtkWidget *rows = gtk_bin_get_child(GTK_BIN(window));
    g_assert_false(gtk_widget_get_mapped(nth_child(rows, 0)));
    GtkWidget *ai = nth_child(rows, 1);
    g_assert_true(gtk_widget_get_mapped(ai));
    GtkWidget *next = gtk_bin_get_child(GTK_BIN(nth_child(ai, 1)));
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(next)), ==, "Tab  交付时间。");
    g_assert_true(gtk_widget_has_focus(entry));

    candidate_popup_hide(popup);
    g_assert_false(gtk_widget_get_visible(window));
    candidate_popup_free(popup);
    gtk_widget_destroy(host);
    g_object_unref(host_style);
    drain_events();
}

int main(int argc, char **argv)
{
    gtk_test_init(&argc, &argv, NULL);
    g_test_add_func("/candidate-popup/device-caret-position-and-rows", test_position_and_rows);
    return g_test_run();
}
