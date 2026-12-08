#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <ibus.h>
#include <rime_api.h>
#include <signal.h>
#include <string.h>
#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include "candidate-popup.h"
#include "pinyin-corrector.h"

#ifndef AGENT_IME_BACKEND_PATH
#define AGENT_IME_BACKEND_PATH "/usr/lib/agent-ime/backend.py"
#endif
#ifndef AGENT_IME_RIME_DATA_DIR
#define AGENT_IME_RIME_DATA_DIR "/usr/share/rime-data"
#endif

#define ENGINE_NAME "agent-ime"
#define BUS_NAME "org.freedesktop.IBus.AgentIME"
#define QUESTION_LIMIT 8192
#define RESPONSE_LIMIT 16384
#define PREVIEW_ROWS 7
#define PREVIEW_WIDTH 54
#define REPLY_PREFIX "可选回复："
#define PREDICTION_CONTEXT_CHARS 240
#define PREDICTION_PINYIN_CHARS 1024
#define PREDICTION_CANDIDATE_CHARS 240
#define PREDICTION_RESULT_CHARS 120
#define LEARNING_QUEUE_LIMIT 16

#define SHORTCUT_MODIFIERS (IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_SHIFT_MASK | \
                            IBUS_MOD4_MASK | IBUS_SUPER_MASK | IBUS_HYPER_MASK | IBUS_META_MASK)
#define RIME_MODIFIERS (IBUS_SHIFT_MASK | IBUS_LOCK_MASK | IBUS_CONTROL_MASK | \
                        IBUS_MOD1_MASK | IBUS_RELEASE_MASK)

typedef enum { NORMAL, DRAFT, WAITING, PREVIEW } AgentMode;

typedef struct {
    const gchar *action;
    const gchar *setting;
    guint key;
    guint modifiers;
} CaptureShortcut;

typedef struct {
    IBusEngine parent;
    RimeSessionId rime;
    gboolean focused;
    gint64 enter_guard_until;
    gboolean private_field;
    gboolean terminal;
    guint purpose;
    guint hints;
    guint capture_keys_down;
    gboolean english;
    guint shift_key;
    gboolean shift_used;
    gint64 shift_pressed_at;

    gboolean knows_surrounding;
    guint anchor;
    guint cursor;
    guint surrounding_hash;
    gchar *selection;
    guint64 context_revision;
    gboolean target_known;
    guint64 target_revision;

    AgentMode mode;
    GString *question;
    gchar *status;
    GPtrArray *preview;
    gchar *insertion;
    guint page;

    GSubprocess *request;
    GCancellable *cancel;
    guint deadline;

    CandidatePopup *popup;
    GSubprocess *prediction_request;
    GCancellable *prediction_cancel;
    guint prediction_delay;
    guint prediction_deadline;
    gchar *prediction_input;
    gchar *prediction_payload;
    gchar *prediction_status;
    GPtrArray *predictions;
    gboolean fallback_predictions;
    guint prediction_key_guard;
    GString *recent_text;
    gchar *continuation_anchor;

    GPtrArray *corrections;
    gchar *correction_input;
    guint correction_base;
    guint correction_count;
} AgentEngine;

typedef struct {
    IBusEngineClass parent_class;
} AgentEngineClass;

G_DEFINE_TYPE(AgentEngine, agent_engine, IBUS_TYPE_ENGINE)

static RimeApi *rime;
static guint shortcut_key = IBUS_KEY_j;
static guint shortcut_modifiers = IBUS_CONTROL_MASK | IBUS_MOD1_MASK;
static CaptureShortcut capture_shortcuts[] = {
    {"screenshot", "screenshot_shortcut", IBUS_KEY_p, IBUS_CONTROL_MASK | IBUS_MOD1_MASK},
    {"record", "record_shortcut", IBUS_KEY_r, IBUS_CONTROL_MASK | IBUS_MOD1_MASK},
};
static gboolean prediction_enabled = FALSE;
static guint prediction_delay_ms = 500;
static gboolean popup_available;
static gboolean correction_enabled = TRUE;
static gboolean initial_english;
static PinyinCorrector *corrector;
static GQueue pending_learning = G_QUEUE_INIT;
static GSubprocess *learning_process;
static guint learning_idle;
static guint learning_deadline;

static const gchar *backend_path(void)
{
    const gchar *path = g_getenv("AGENT_IME_BACKEND");
    return path && *path ? path : AGENT_IME_BACKEND_PATH;
}

static void show_composition(AgentEngine *self);
static void popup_selected(gboolean ai, guint index, gpointer data);
static void append_json_string(GString *json, const gchar *text);

static void clear_shift(AgentEngine *self)
{
    self->shift_key = 0;
    self->shift_used = FALSE;
    self->shift_pressed_at = 0;
}

static IBusProperty *input_mode_property(AgentEngine *self)
{
    IBusProperty *property = ibus_property_new("InputMode", PROP_TYPE_NORMAL,
        ibus_text_new_from_string(self->english ? "英文输入" : "中文输入"), "",
        ibus_text_new_from_string("单按 Shift 或 Ctrl+空格切换中英文"),
        TRUE, TRUE, PROP_STATE_UNCHECKED, NULL);
    ibus_property_set_symbol(property, ibus_text_new_from_string(self->english ? "EN" : "中"));
    return property;
}

static void register_input_mode(AgentEngine *self)
{
    IBusPropList *properties = ibus_prop_list_new();
    ibus_prop_list_append(properties, input_mode_property(self));
    ibus_engine_register_properties(IBUS_ENGINE(self), properties);
}

static void clear_corrections(AgentEngine *self)
{
    g_clear_pointer(&self->corrections, g_ptr_array_unref);
    g_clear_pointer(&self->correction_input, g_free);
    self->correction_base = 0;
    self->correction_count = 0;
}

static void clear_prediction_request(AgentEngine *self)
{
    g_clear_handle_id(&self->prediction_delay, g_source_remove);
    g_clear_handle_id(&self->prediction_deadline, g_source_remove);
    if (self->prediction_request) {
        g_cancellable_cancel(self->prediction_cancel);
        g_subprocess_force_exit(self->prediction_request);
        g_clear_object(&self->prediction_request);
        g_clear_object(&self->prediction_cancel);
    }
}

static void clear_prediction(AgentEngine *self)
{
    clear_prediction_request(self);
    g_clear_pointer(&self->prediction_input, g_free);
    g_clear_pointer(&self->prediction_payload, g_free);
    g_clear_pointer(&self->prediction_status, g_free);
    g_clear_pointer(&self->predictions, g_ptr_array_unref);
    g_clear_pointer(&self->continuation_anchor, g_free);
    self->fallback_predictions = FALSE;
}

static gboolean ensure_rime(AgentEngine *self)
{
    if (!self->rime || !rime->find_session(self->rime)) {
        self->rime = rime->create_session();
        if (self->rime && !rime->select_schema(self->rime, "luna_pinyin_simp")) {
            rime->destroy_session(self->rime);
            self->rime = 0;
        }
        if (self->rime)
            rime->set_option(self->rime, "ascii_mode", self->english);
    }
    return self->rime != 0;
}

static void hide_ui(IBusEngine *engine)
{
    AgentEngine *self = (AgentEngine *)engine;
    self->fallback_predictions = FALSE;
    candidate_popup_hide(self->popup);
    ibus_engine_update_preedit_text_with_mode(
        engine, ibus_text_new_from_string(""), 0, FALSE, IBUS_ENGINE_PREEDIT_CLEAR);
    ibus_engine_hide_lookup_table(engine);
    ibus_engine_hide_auxiliary_text(engine);
}

static void show_auxiliary(AgentEngine *self, const gchar *message)
{
    ibus_engine_update_auxiliary_text(IBUS_ENGINE(self), ibus_text_new_from_string(message), TRUE);
}

static void set_status(AgentEngine *self, const gchar *message)
{
    g_free(self->status);
    self->status = g_strdup(message);
}

static void launch_capture(AgentEngine *self, const gchar *action)
{
    const gchar *override = g_getenv("AGENT_IME_CAPTURE");
    g_autofree gchar *directory = g_path_get_dirname(backend_path());
    g_autofree gchar *sibling = g_build_filename(directory, "capture.py", NULL);
    const gchar *script = override && g_path_is_absolute(override) ? override :
        g_path_is_absolute(sibling) ? sibling : "/usr/lib/agent-ime/capture.py";
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) process = NULL;
    if (g_file_test(script, G_FILE_TEST_IS_REGULAR)) {
        clear_prediction(self);
        hide_ui(IBUS_ENGINE(self));
        g_autoptr(GSubprocessLauncher) launcher =
            g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE);
        g_subprocess_launcher_unsetenv(launcher, "AGENT_IME_API_KEY");
        g_subprocess_launcher_unsetenv(launcher, "AGENT_IME_CONFIG");
        process = g_subprocess_launcher_spawn(launcher, &error, "/usr/bin/python3", script,
                                              action, NULL);
    }
    if (!process) {
        if (error)
            g_warning("Cannot start capture helper: %s", error->message);
        set_status(self, "无法启动截屏或录屏，请检查安装");
        show_auxiliary(self, self->status);
    }
}

static gboolean handle_capture_key(AgentEngine *self, guint key, guint modifiers, gboolean release)
{
    for (guint i = 0; i < G_N_ELEMENTS(capture_shortcuts); i++) {
        const CaptureShortcut *shortcut = &capture_shortcuts[i];
        if (key != shortcut->key)
            continue;
        guint bit = 1u << i;
        if (self->capture_keys_down & bit) {
            if (release)
                self->capture_keys_down &= ~bit;
            return TRUE;
        }
        if (!release && modifiers == shortcut->modifiers && self->focused && !self->terminal) {
            self->capture_keys_down |= bit;
            launch_capture(self, shortcut->action);
            return TRUE;
        }
    }
    return FALSE;
}

static void clear_request(AgentEngine *self)
{
    g_clear_handle_id(&self->deadline, g_source_remove);
    if (self->request) {
        g_cancellable_cancel(self->cancel);
        g_subprocess_force_exit(self->request);
        g_clear_object(&self->request);
        g_clear_object(&self->cancel);
    }
}

static void clear_mode(AgentEngine *self)
{
    clear_shift(self);
    clear_corrections(self);
    clear_prediction(self);
    clear_request(self);
    self->mode = NORMAL;
    self->target_known = FALSE;
    g_string_truncate(self->question, 0);
    g_clear_pointer(&self->status, g_free);
    g_clear_pointer(&self->preview, g_ptr_array_unref);
    g_clear_pointer(&self->insertion, g_free);
    if (self->rime) {
        rime->clear_composition(self->rime);
        rime->set_option(self->rime, "ascii_mode", self->english);
    }
}

static void set_english(AgentEngine *self, gboolean english)
{
    /* Preserve unconfirmed typing as typed, rather than choosing a Chinese
     * candidate or passing a mode change through the learning pipeline. */
    const gchar *input = self->rime ? rime->get_input(self->rime) : NULL;
    g_autofree gchar *pending = g_strdup(input ? input : "");
    clear_mode(self);
    g_string_truncate(self->recent_text, 0);
    self->english = english;
    if (self->rime)
        rime->set_option(self->rime, "ascii_mode", english);
    hide_ui(IBUS_ENGINE(self));
    if (*pending)
        ibus_engine_commit_text(IBUS_ENGINE(self), ibus_text_new_from_string(pending));
    ibus_engine_update_property(IBUS_ENGINE(self), input_mode_property(self));
}

static gboolean language_key(AgentEngine *self, guint keyval, guint modifiers,
                             gboolean release, gboolean *handled)
{
    *handled = FALSE;
    if (self->mode != NORMAL || !self->focused)
        return FALSE;
    gboolean shift = keyval == IBUS_KEY_Shift_L || keyval == IBUS_KEY_Shift_R;
    if (self->shift_key && keyval != self->shift_key)
        self->shift_used = TRUE;
    if (shift) {
        if (!release && !self->shift_key) {
            self->shift_key = keyval;
            self->shift_used = (modifiers & ~IBUS_SHIFT_MASK) != 0;
            self->shift_pressed_at = g_get_monotonic_time();
        } else if (release && self->shift_key == keyval) {
            gboolean toggle = !self->shift_used && !(modifiers & ~IBUS_SHIFT_MASK) &&
                g_get_monotonic_time() - self->shift_pressed_at <= 500 * G_TIME_SPAN_MILLISECOND;
            clear_shift(self);
            if (toggle) {
                set_english(self, !self->english);
                *handled = TRUE;
            }
        }
        /* Rime's two Shift keys have different switching behavior. Handle
         * neither there, including the release after an uppercase chord. */
        return TRUE;
    }
    if (!release && modifiers == IBUS_CONTROL_MASK && keyval == IBUS_KEY_space) {
        set_english(self, !self->english);
        self->prediction_key_guard = keyval;
        *handled = TRUE;
        return TRUE;
    }
    if (keyval == IBUS_KEY_Caps_Lock) {
        if (!release && !self->english)
            set_english(self, TRUE);
        return TRUE; /* Let the application retain normal Caps Lock state. */
    }
    return FALSE;
}

static void clear_surrounding(AgentEngine *self)
{
    self->knows_surrounding = FALSE;
    g_clear_pointer(&self->selection, g_free);
    self->context_revision++;
}

/* Replace control characters, keeping line breaks only in the preview. */
static gchar *clean_text(const gchar *input, gboolean keep_lines)
{
    GString *text = g_string_new(NULL);
    for (const gchar *p = input; *p; p = g_utf8_next_char(p)) {
        gunichar ch = g_utf8_get_char(p);
        if (ch == '\n' && keep_lines)
            g_string_append_c(text, '\n');
        else if (ch == '\n' || ch == '\t')
            g_string_append_c(text, ' ');
        else if (g_unichar_isprint(ch) && g_unichar_type(ch) != G_UNICODE_FORMAT)
            g_string_append_unichar(text, ch);
    }
    return g_string_free(text, FALSE);
}

static const gchar *raw_pinyin(AgentEngine *self)
{
    const gchar *input = self->rime ? rime->get_input(self->rime) : NULL;
    return input ? input : "";
}

static gboolean prediction_field(AgentEngine *self)
{
    return self->focused && self->mode == NORMAL && !self->english &&
        !self->private_field && !self->terminal;
}

static void schedule_learning(void);

static gboolean learning_timeout(gpointer unused)
{
    (void)unused;
    learning_deadline = 0;
    g_subprocess_force_exit(learning_process);
    return G_SOURCE_REMOVE;
}

static void learning_finished(GObject *object, GAsyncResult *result, gpointer unused)
{
    (void)unused;
    g_subprocess_communicate_utf8_finish(G_SUBPROCESS(object), result, NULL, NULL, NULL);
    g_clear_handle_id(&learning_deadline, g_source_remove);
    g_clear_object(&learning_process);
    schedule_learning();
}

static gboolean start_learning(gpointer unused)
{
    (void)unused;
    learning_idle = 0;
    g_autofree gchar *payload = g_queue_pop_head(&pending_learning);
    learning_process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
        NULL, "/usr/bin/python3", backend_path(), "--learn", NULL);
    if (!learning_process) {
        g_queue_clear_full(&pending_learning, g_free);
        return G_SOURCE_REMOVE;
    }
    learning_deadline = g_timeout_add_seconds(3, learning_timeout, NULL);
    g_subprocess_communicate_utf8_async(learning_process, payload, NULL, learning_finished, NULL);
    return G_SOURCE_REMOVE;
}

static void schedule_learning(void)
{
    if (!learning_idle && !learning_process && !g_queue_is_empty(&pending_learning))
        learning_idle = g_idle_add(start_learning, NULL);
}

static void queue_learning(const gchar *pinyin, const gchar *context, const gchar *text)
{
    if (g_utf8_strlen(pinyin, -1) > PREDICTION_PINYIN_CHARS ||
        g_utf8_strlen(text, -1) > PREDICTION_RESULT_CHARS ||
        g_queue_get_length(&pending_learning) >= LEARNING_QUEUE_LIMIT)
        return;
    const gchar *p = text;
    while (*p && g_unichar_get_script(g_utf8_get_char(p)) != G_UNICODE_SCRIPT_HAN)
        p = g_utf8_next_char(p);
    if (!*p)
        return;

    GString *payload = g_string_new("{\"pinyin\":");
    append_json_string(payload, pinyin);
    g_string_append(payload, ",\"context\":");
    append_json_string(payload, context);
    g_string_append(payload, ",\"text\":");
    append_json_string(payload, text);
    g_string_append_c(payload, '}');
    g_queue_push_tail(&pending_learning, g_string_free(payload, FALSE));
    schedule_learning();
}

static void commit_normal(AgentEngine *self, const gchar *text, const gchar *pinyin)
{
    ibus_engine_commit_text(IBUS_ENGINE(self), ibus_text_new_from_string(text));
    if (!prediction_enabled || !prediction_field(self))
        return;

    g_autofree gchar *clean = clean_text(text, FALSE);
    queue_learning(pinyin ? pinyin : "", self->recent_text->str, clean);
    g_string_append(self->recent_text, clean);
    glong excess = g_utf8_strlen(self->recent_text->str, -1) - PREDICTION_CONTEXT_CHARS;
    if (excess > 0) {
        const gchar *head = self->recent_text->str;
        g_string_erase(self->recent_text, 0, g_utf8_offset_to_pointer(head, excess) - head);
    }
}

static void append_question(AgentEngine *self, const gchar *text)
{
    if (strlen(text) > QUESTION_LIMIT - self->question->len) {
        set_status(self, "问题太长，请缩短后再试");
        return;
    }
    g_string_append(self->question, text);
}

static void deliver_rime_commit(AgentEngine *self, const gchar *pinyin)
{
    RIME_STRUCT(RimeCommit, commit);
    if (!self->rime || !rime->get_commit(self->rime, &commit))
        return;
    if (commit.text) {
        if (self->mode == DRAFT)
            append_question(self, commit.text);
        else
            commit_normal(self, commit.text, pinyin);
    }
    rime->free_commit(&commit);
}

static void show_fallback_candidates(IBusEngine *engine, const RimeContext *context)
{
    AgentEngine *self = (AgentEngine *)engine;
    const RimeMenu *menu = &context->menu;
    guint total = menu->num_candidates + self->correction_count;
    if (!total) {
        ibus_engine_hide_lookup_table(engine);
        return;
    }
    IBusLookupTable *table = ibus_lookup_table_new(MAX(1u, MAX((guint)menu->page_size, total)),
                                                   0, menu->num_candidates > 0, FALSE);
    ibus_lookup_table_set_orientation(table, IBUS_ORIENTATION_HORIZONTAL);
    guint offset = menu->page_no > 0 ? menu->page_size : 0;
    for (guint i = 0; i < offset; i++)
        ibus_lookup_table_append_candidate(table, ibus_text_new_from_string(""));
    guint select_keys = menu->select_keys ? strlen(menu->select_keys) : 0;
    for (gint i = 0; i < menu->num_candidates; i++) {
        const RimeCandidate *candidate = &menu->candidates[i];
        g_autofree gchar *line = candidate->comment && *candidate->comment
            ? g_strdup_printf("%s  %s", candidate->text, candidate->comment)
            : g_strdup(candidate->text);
        ibus_lookup_table_append_candidate(table, ibus_text_new_from_string(line));
        IBusText *label;
        if (context->select_labels && context->select_labels[i])
            label = ibus_text_new_from_string(context->select_labels[i]);
        else if ((guint)i < select_keys)
            label = ibus_text_new_from_unichar(menu->select_keys[i]);
        else
            label = ibus_text_new_from_printf("%d", (i + 1) % 10);
        ibus_lookup_table_append_label(table, label);
    }
    for (guint i = 0; i < self->correction_count; i++) {
        PinyinCorrection *correction = g_ptr_array_index(self->corrections, i);
        ibus_lookup_table_append_candidate(table,
            ibus_text_new_from_printf("%s〔纠错〕", correction->text));
        ibus_lookup_table_append_label(table,
            ibus_text_new_from_printf("%u", self->correction_base + i + 1));
    }
    if (menu->num_candidates > 0 && !menu->is_last_page)
        ibus_lookup_table_append_candidate(table, ibus_text_new_from_string(""));
    ibus_lookup_table_set_cursor_pos(table, offset + (menu->num_candidates > 0
        ? CLAMP(menu->highlighted_candidate_index, 0, menu->num_candidates - 1) : 0));
    ibus_engine_update_lookup_table(engine, table, TRUE);
}

static void append_json_string(GString *json, const gchar *text)
{
    g_string_append_c(json, '"');
    for (const guchar *p = (const guchar *)text; *p; p++) {
        if (*p == '"' || *p == '\\') {
            g_string_append_c(json, '\\');
            g_string_append_c(json, *p);
        } else if (*p < 0x20) {
            g_string_append_printf(json, "\\u%04x", *p);
        } else {
            g_string_append_c(json, *p);
        }
    }
    g_string_append_c(json, '"');
}

static void prediction_finished(GObject *object, GAsyncResult *result, gpointer data)
{
    AgentEngine *self = data;
    GSubprocess *process = G_SUBPROCESS(object);
    g_autofree gchar *output = NULL;
    g_autofree gchar *details = NULL;
    gboolean done = g_subprocess_communicate_utf8_finish(process, result, &output, &details, NULL);
    if (self->prediction_request == process) {
        g_clear_handle_id(&self->prediction_deadline, g_source_remove);
        g_clear_object(&self->prediction_request);
        g_clear_object(&self->prediction_cancel);
        g_clear_pointer(&self->prediction_status, g_free);
        self->predictions = g_ptr_array_new_with_free_func(g_free);
        if (done && g_subprocess_get_successful(process) && output &&
            strlen(output) <= RESPONSE_LIMIT && g_utf8_validate(output, -1, NULL)) {
            g_auto(GStrv) lines = g_strsplit(output, "\n", -1);
            for (gchar **line = lines; *line && self->predictions->len < 3; line++) {
                g_autofree gchar *text = clean_text(*line, FALSE);
                g_strstrip(text);
                if (*text && g_utf8_strlen(text, -1) <= PREDICTION_RESULT_CHARS &&
                    !g_ptr_array_find_with_equal_func(self->predictions, text,
                                                      (GEqualFunc)g_str_equal, NULL))
                    g_ptr_array_add(self->predictions, g_steal_pointer(&text));
            }
            if (!self->predictions->len)
                self->prediction_status = g_strdup("暂无推荐，继续输入");
        } else if (details && *g_strstrip(details) && strlen(details) < 256 &&
                   g_utf8_validate(details, -1, NULL)) {
            self->prediction_status = clean_text(details, FALSE);
        } else {
            self->prediction_status = g_strdup("预测暂不可用，普通候选可照常选择");
        }
        if (self->focused && self->mode == NORMAL)
            show_composition(self);
    }
    g_object_unref(self);
}

static gboolean prediction_timeout(gpointer data)
{
    AgentEngine *self = data;
    self->prediction_deadline = 0;
    clear_prediction_request(self);
    g_free(self->prediction_status);
    self->prediction_status = g_strdup("预测超时，继续输入可重试");
    show_composition(self);
    return G_SOURCE_REMOVE;
}

static gboolean start_prediction(gpointer data)
{
    AgentEngine *self = data;
    self->prediction_delay = 0;
    if (!prediction_field(self))
        return G_SOURCE_REMOVE;
    self->prediction_request = g_subprocess_new(
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
        G_SUBPROCESS_FLAGS_STDERR_PIPE, NULL, "/usr/bin/python3", backend_path(),
        "--predict", "--lines", NULL);
    g_free(self->prediction_status);
    if (!self->prediction_request) {
        self->prediction_status = g_strdup("无法启动 AI 预测");
    } else {
        self->prediction_status = g_strdup("正在预测…");
        self->prediction_cancel = g_cancellable_new();
        self->prediction_deadline = g_timeout_add_seconds_full(
            G_PRIORITY_DEFAULT, 18, prediction_timeout, g_object_ref(self), g_object_unref);
        g_subprocess_communicate_utf8_async(self->prediction_request, self->prediction_payload,
            self->prediction_cancel, prediction_finished, g_object_ref(self));
    }
    show_composition(self);
    return G_SOURCE_REMOVE;
}

static gboolean continuing_prediction(AgentEngine *self)
{
    return self->prediction_input && !*self->prediction_input;
}

static void schedule_prediction(AgentEngine *self, const gchar *input,
                                const RimeContext *context, const gchar *confirmed)
{
    clear_prediction(self);
    self->prediction_input = g_strdup(input);
    if (!prediction_enabled) {
        self->prediction_status = g_strdup("AI 预测已关闭");
        return;
    }
    if (!prediction_field(self)) {
        self->prediction_status = g_strdup("此输入框不启用 AI 预测");
        return;
    }
    if (g_utf8_strlen(input, -1) > PREDICTION_PINYIN_CHARS) {
        self->prediction_status = g_strdup("拼音过长，请先选字");
        return;
    }
    GString *payload = g_string_new("{\"pinyin\":");
    append_json_string(payload, input);
    g_string_append(payload, ",\"context\":");
    append_json_string(payload, self->recent_text->str);
    g_string_append(payload, ",\"candidates\":[");
    gint candidate_limit = context ? context->menu.num_candidates : 0;
    for (gint i = 0, added = 0; i < candidate_limit && added < 5; i++) {
        const gchar *raw = context->menu.candidates[i].text;
        if (!raw || !g_utf8_validate(raw, -1, NULL))
            continue;
        g_autofree gchar *text = clean_text(raw, FALSE);
        if (!*g_strstrip(text))
            continue;
        if (g_utf8_strlen(text, -1) > PREDICTION_CANDIDATE_CHARS)
            *g_utf8_offset_to_pointer(text, PREDICTION_CANDIDATE_CHARS) = '\0';
        if (added++)
            g_string_append_c(payload, ',');
        append_json_string(payload, text);
    }
    g_string_append(payload, "]}");
    self->prediction_payload = g_string_free(payload, FALSE);
    if (confirmed) {
        self->continuation_anchor = g_strdup(confirmed);
        start_prediction(self);
    } else {
        self->prediction_status = g_strdup("稍候预测…");
        self->prediction_delay = g_timeout_add_full(G_PRIORITY_DEFAULT, prediction_delay_ms,
            start_prediction, g_object_ref(self), g_object_unref);
    }
}

static void update_prediction(AgentEngine *self, const RimeContext *context)
{
    const gchar *input = raw_pinyin(self);
    if (!*input && continuing_prediction(self) && prediction_field(self))
        return;
    if (self->mode != NORMAL || !*input) {
        clear_prediction(self);
        return;
    }
    if (g_strcmp0(input, self->prediction_input))
        schedule_prediction(self, input, context, NULL);
}

static void update_corrections(AgentEngine *self, const RimeContext *context)
{
    const RimeMenu *menu = &context->menu;
    const gchar *input = self->rime ? rime->get_input(self->rime) : NULL;
    self->correction_count = 0;
    if (!correction_enabled || !corrector || self->english || self->mode != NORMAL || !self->focused ||
        self->private_field || self->terminal || !input || !*input ||
        context->composition.sel_start > 0 || rime->get_caret_pos(self->rime) != strlen(input)) {
        clear_corrections(self);
        return;
    }
    if (menu->page_no > 0 || menu->num_candidates >= 9)
        return;
    if (g_strcmp0(input, self->correction_input)) {
        clear_corrections(self);
        self->correction_input = g_strdup(input);
        self->corrections = pinyin_corrector_query(corrector, input, 3);
    }
    self->correction_base = menu->num_candidates;
    self->correction_count = self->corrections
        ? MIN(MIN(2u, self->corrections->len), 9u - self->correction_base) : 0;
}

static void show_fallback_predictions(AgentEngine *self)
{
    IBusLookupTable *table = ibus_lookup_table_new(self->predictions->len, 0, FALSE, FALSE);
    ibus_lookup_table_set_orientation(table, IBUS_ORIENTATION_HORIZONTAL);
    for (guint i = 0; i < self->predictions->len; i++) {
        ibus_lookup_table_append_candidate(table,
            ibus_text_new_from_string(g_ptr_array_index(self->predictions, i)));
        ibus_lookup_table_append_label(table, i == 0 ? ibus_text_new_from_string("Tab") :
            ibus_text_new_from_printf("Alt+%u", i + 1));
    }
    ibus_engine_update_lookup_table(IBUS_ENGINE(self), table, TRUE);
}

static void show_rime_candidates(AgentEngine *self, const RimeContext *context)
{
    IBusEngine *engine = IBUS_ENGINE(self);
    const RimeMenu *menu = &context->menu;
    update_corrections(self, context);
    guint total = menu->num_candidates + self->correction_count;
    update_prediction(self, context);
    guint prediction_count = self->predictions ? self->predictions->len : 0;
    gboolean show_ai = prediction_count || self->prediction_request || self->prediction_delay ||
        (prediction_enabled && prediction_field(self) && *raw_pinyin(self) && self->prediction_status);
    self->fallback_predictions = FALSE;
    if (!self->popup) {
        if (!total && prediction_count) {
            self->fallback_predictions = TRUE;
            show_fallback_predictions(self);
        } else {
            show_fallback_candidates(engine, context);
        }
        if (self->mode == NORMAL && (total || show_ai)) {
            g_autofree gchar *line = prediction_count
                ? g_strdup_printf("AI · Tab %s", (gchar *)g_ptr_array_index(self->predictions, 0))
                : g_strdup(self->prediction_status ? self->prediction_status : "AI 预测已关闭");
            show_auxiliary(self, line);
        } else if (self->mode == NORMAL) {
            ibus_engine_hide_auxiliary_text(engine);
        }
        return;
    }
    ibus_engine_hide_lookup_table(engine);
    if (!self->focused || (!total && !show_ai)) {
        candidate_popup_hide(self->popup);
        return;
    }
    g_auto(GStrv) normal = g_new0(gchar *, total + 1);
    g_auto(GStrv) labels = g_new0(gchar *, total + 1);
    guint select_keys = menu->select_keys ? strlen(menu->select_keys) : 0;
    for (gint i = 0; i < menu->num_candidates; i++) {
        const RimeCandidate *candidate = &menu->candidates[i];
        normal[i] = candidate->comment && *candidate->comment
            ? g_strdup_printf("%s %s", candidate->text, candidate->comment)
            : g_strdup(candidate->text);
        if (context->select_labels && context->select_labels[i])
            labels[i] = g_strdup(context->select_labels[i]);
        else if ((guint)i < select_keys)
            labels[i] = g_strdup_printf("%c", menu->select_keys[i]);
        else
            labels[i] = g_strdup_printf("%d", (i + 1) % 10);
    }
    for (guint i = 0; i < self->correction_count; i++) {
        PinyinCorrection *candidate = g_ptr_array_index(self->corrections, i);
        guint index = self->correction_base + i;
        normal[index] = g_strdup_printf("%s〔纠错〕", candidate->text);
        labels[index] = g_strdup_printf("%u", index + 1);
    }
    const gchar *status = self->mode == DRAFT ? "建议模式 · Ctrl+Enter 提交" :
        self->prediction_status ? self->prediction_status :
        prediction_enabled ? "继续输入以获取推荐" : "AI 预测已关闭";
    candidate_popup_update(self->popup, (const gchar *const *)normal,
        (const gchar *const *)labels, total,
        menu->num_candidates > 0
            ? (guint)CLAMP(menu->highlighted_candidate_index, 0, menu->num_candidates - 1)
            : G_MAXUINT,
        self->predictions ? (const gchar *const *)self->predictions->pdata : NULL,
        prediction_count, status,
        menu->page_no > 0, menu->num_candidates > 0 && !menu->is_last_page);
}

static void show_draft(AgentEngine *self, const gchar *composition)
{
    if (self->status) {
        show_auxiliary(self, self->status);
        return;
    }
    g_autofree gchar *plain = clean_text(self->question->str, FALSE);
    glong chars = g_utf8_strlen(plain, -1);
    const gchar *tail = g_utf8_offset_to_pointer(plain, MAX(0, chars - 27));
    g_autofree gchar *message = g_strdup_printf("提建议 · Ctrl+Enter 提交  Esc 取消\n%s%s%s%s",
        chars > 27 ? "…" : "", tail, *tail && *composition ? "  " : "", composition);
    show_auxiliary(self, message);
}

static void show_composition(AgentEngine *self)
{
    IBusEngine *engine = IBUS_ENGINE(self);
    if (self->mode == NORMAL && self->english) {
        clear_corrections(self);
        clear_prediction(self);
        hide_ui(engine);
        return;
    }
    RIME_STRUCT(RimeContext, context);
    gboolean have_context = self->rime && rime->get_context(self->rime, &context);
    const gchar *preedit = have_context && context.composition.preedit
        ? context.composition.preedit : "";
    if (self->mode == DRAFT) {
        show_draft(self, preedit);
    } else if (*preedit) {
        IBusText *text = ibus_text_new_from_string(preedit);
        ibus_text_append_attribute(text, IBUS_ATTR_TYPE_UNDERLINE, IBUS_ATTR_UNDERLINE_SINGLE,
                                   0, ibus_text_get_length(text));
        guint cursor = g_utf8_strlen(preedit, CLAMP(context.composition.cursor_pos,
                                                    0, (gint)strlen(preedit)));
        ibus_engine_update_preedit_text_with_mode(engine, text, cursor, TRUE,
                                                  IBUS_ENGINE_PREEDIT_CLEAR);
    } else {
        ibus_engine_hide_preedit_text(engine);
    }
    if (have_context) {
        show_rime_candidates(self, &context);
        rime->free_context(&context);
    } else if (continuing_prediction(self) || *raw_pinyin(self)) {
        RimeContext empty = {0};
        show_rime_candidates(self, &empty);
    } else {
        clear_corrections(self);
        clear_prediction(self);
        candidate_popup_hide(self->popup);
        ibus_engine_hide_lookup_table(engine);
    }
}

static gboolean target_matches(AgentEngine *self)
{
    return self->focused && !self->private_field && !self->terminal &&
        (self->target_known ? self->knows_surrounding &&
                              self->target_revision == self->context_revision :
                              !self->knows_surrounding || self->cursor == self->anchor);
}

static void discard_changed_target(AgentEngine *self)
{
    clear_mode(self);
    hide_ui(IBUS_ENGINE(self));
    if (self->focused && !self->private_field && !self->terminal) {
        set_status(self, "输入位置已变化，请重新打开建议");
        show_auxiliary(self, self->status);
    }
}

static void show_preview(AgentEngine *self)
{
    IBusLookupTable *table = ibus_lookup_table_new(PREVIEW_ROWS, 0, FALSE, FALSE);
    ibus_lookup_table_set_orientation(table, IBUS_ORIENTATION_VERTICAL);
    for (guint i = 0; i < PREVIEW_ROWS; i++)
        ibus_lookup_table_append_label(table, ibus_text_new_from_string(" "));
    for (guint i = 0; i < self->preview->len; i++)
        ibus_lookup_table_append_candidate(table,
            ibus_text_new_from_string(g_ptr_array_index(self->preview, i)));
    ibus_lookup_table_set_cursor_pos(table, self->page * PREVIEW_ROWS);
    ibus_engine_update_lookup_table(IBUS_ENGINE(self), table, TRUE);
    guint pages = (self->preview->len + PREVIEW_ROWS - 1) / PREVIEW_ROWS;
    const gchar *enter_label = self->page + 1 < pages ? "下一页" : "插入";
    g_autofree gchar *title = pages > 1
        ? g_strdup_printf("建议 %u/%u · PgUp/PgDn 翻页 · Enter %s  Esc 关闭",
                          self->page + 1, pages, enter_label)
        : g_strdup("建议 · Enter 插入  Esc 关闭");
    show_auxiliary(self, title);
}

static void load_preview(AgentEngine *self, const gchar *output)
{
    self->mode = PREVIEW;
    self->page = 0;
    self->preview = g_ptr_array_new_with_free_func(g_free);
    g_auto(GStrv) lines = g_strsplit(output, "\n", -1);
    const gchar *reply = NULL;
    for (gchar **line = lines; *line; line++) {
        if (!line[1] && g_str_has_prefix(*line, REPLY_PREFIX)) {
            const gchar *candidate = *line + strlen(REPLY_PREFIX);
            while (g_ascii_isspace(*candidate))
                candidate++;
            if (*candidate)
                reply = candidate;
        }
        const gchar *start = *line;
        guint width = 0;
        for (const gchar *p = start; *p; p = g_utf8_next_char(p)) {
            guint char_width = g_unichar_iswide(g_utf8_get_char(p)) ? 2 : 1;
            if (width + char_width > PREVIEW_WIDTH) {
                g_ptr_array_add(self->preview, g_strndup(start, p - start));
                start = p;
                width = 0;
            }
            width += char_width;
        }
        g_ptr_array_add(self->preview, *start ? g_strdup(start) : g_strdup(" "));
    }
    self->insertion = clean_text(reply ? reply : output, FALSE);
    show_preview(self);
}

static void request_failed(AgentEngine *self, const gchar *message)
{
    self->mode = DRAFT;
    set_status(self, message);
    show_composition(self);
}

static void advice_finished(GObject *object, GAsyncResult *result, gpointer data)
{
    AgentEngine *self = data;
    GSubprocess *process = G_SUBPROCESS(object);
    g_autofree gchar *output = NULL;
    g_autofree gchar *details = NULL;
    gboolean done = g_subprocess_communicate_utf8_finish(process, result, &output, &details, NULL);

    if (self->request == process) {
        g_clear_handle_id(&self->deadline, g_source_remove);
        g_clear_object(&self->request);
        g_clear_object(&self->cancel);
        if (!target_matches(self)) {
            discard_changed_target(self);
        } else if (done && g_subprocess_get_successful(process) && output &&
                   strlen(output) <= RESPONSE_LIMIT) {
            g_autofree gchar *text = clean_text(output, TRUE);
            if (*g_strstrip(text))
                load_preview(self, text);
            else
                request_failed(self, "智能体未返回建议 · Ctrl+Enter 重试  Esc 取消");
        } else if (details && *g_strstrip(details) && strlen(details) < 256) {
            g_autofree gchar *text = clean_text(details, FALSE);
            g_autofree gchar *message = g_strdup_printf("%s · Ctrl+Enter 重试  Esc 取消", text);
            request_failed(self, message);
        } else {
            request_failed(self, "生成建议失败 · Ctrl+Enter 重试  Esc 取消");
        }
    }
    g_object_unref(self);
}

static gboolean advice_timeout(gpointer data)
{
    AgentEngine *self = data;
    self->deadline = 0;
    clear_request(self);
    request_failed(self, "等待智能体超时 · Ctrl+Enter 重试  Esc 取消");
    return G_SOURCE_REMOVE;
}

static gboolean has_rime_input(AgentEngine *self)
{
    const gchar *input = self->rime ? rime->get_input(self->rime) : NULL;
    return input && *input;
}

static void flush_rime_question(AgentEngine *self)
{
    if (!has_rime_input(self))
        return;
    g_autofree gchar *raw = g_strdup(rime->get_input(self->rime));
    if (!rime->commit_composition(self->rime)) {
        rime->clear_composition(self->rime);
        append_question(self, raw);
    }
    deliver_rime_commit(self, NULL);
}

static void start_request(AgentEngine *self)
{
    candidate_popup_hide(self->popup);
    set_status(self, NULL);
    flush_rime_question(self);
    g_autofree gchar *question = g_strdup(self->question->str);
    if (!*g_strstrip(question)) {
        request_failed(self, "请输入问题 · Ctrl+Enter 提交  Esc 取消");
        return;
    }
    if (!target_matches(self)) {
        discard_changed_target(self);
        return;
    }
    self->request = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                     G_SUBPROCESS_FLAGS_STDERR_PIPE, NULL,
                                     "/usr/bin/python3", backend_path(), NULL);
    if (!self->request) {
        request_failed(self, "无法启动智能体 · Ctrl+Enter 重试  Esc 取消");
        return;
    }
    self->mode = WAITING;
    self->cancel = g_cancellable_new();
    self->deadline = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, 20, advice_timeout,
                                                g_object_ref(self), g_object_unref);
    ibus_engine_hide_lookup_table(IBUS_ENGINE(self));
    show_auxiliary(self, "正在生成建议…  Esc 取消");
    g_subprocess_communicate_utf8_async(self->request, question, self->cancel,
                                        advice_finished, g_object_ref(self));
}

static void start_draft(AgentEngine *self)
{
    clear_corrections(self);
    clear_prediction(self);
    if (self->knows_surrounding && self->cursor != self->anchor && !self->selection) {
        set_status(self, "选区太长，请缩短选区再打开建议");
        show_auxiliary(self, self->status);
        return;
    }
    set_status(self, NULL);
    self->mode = DRAFT;
    self->target_known = self->knows_surrounding;
    self->target_revision = self->context_revision;
    if (self->selection)
        append_question(self, self->selection);
    flush_rime_question(self);
    hide_ui(IBUS_ENGINE(self));
    show_composition(self);
}

static void page_preview(AgentEngine *self, gboolean forward)
{
    if (forward && (self->page + 1) * PREVIEW_ROWS < self->preview->len)
        self->page++;
    else if (!forward && self->page > 0)
        self->page--;
    show_preview(self);
}

static void confirm_preview(AgentEngine *self)
{
    self->enter_guard_until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    if (!target_matches(self)) {
        discard_changed_target(self);
        return;
    }
    if ((self->page + 1) * PREVIEW_ROWS < self->preview->len) {
        page_preview(self, TRUE);
        return;
    }
    g_autofree gchar *text = g_steal_pointer(&self->insertion);
    clear_mode(self);
    hide_ui(IBUS_ENGINE(self));
    if (text && *text)
        ibus_engine_commit_text(IBUS_ENGINE(self), ibus_text_new_from_string(text));
}

static void edit_draft(AgentEngine *self, guint keyval, guint state, guint modifiers)
{
    set_status(self, NULL);
    if (modifiers == IBUS_CONTROL_MASK && (keyval == IBUS_KEY_u || keyval == IBUS_KEY_U)) {
        if (self->rime)
            rime->clear_composition(self->rime);
        g_string_truncate(self->question, 0);
    } else if (modifiers == IBUS_CONTROL_MASK && (keyval == IBUS_KEY_v || keyval == IBUS_KEY_V)) {
        set_status(self, "请先在应用内粘贴并选中文字，再打开建议");
    } else {
        gboolean handled = ensure_rime(self) &&
            rime->process_key(self->rime, keyval, state & RIME_MODIFIERS);
        deliver_rime_commit(self, NULL);
        if (!handled && keyval == IBUS_KEY_BackSpace && self->question->len && !has_rime_input(self)) {
            const gchar *last = g_utf8_find_prev_char(self->question->str,
                                                      self->question->str + self->question->len);
            g_string_truncate(self->question, last - self->question->str);
        } else if (!handled && !(modifiers & ~IBUS_SHIFT_MASK)) {
            gunichar ch = ibus_keyval_to_unicode(keyval);
            if (g_unichar_isprint(ch)) {
                gchar character[7] = {0};
                g_unichar_to_utf8(ch, character);
                append_question(self, character);
            }
        }
    }
    show_composition(self);
}

static gboolean choose_correction(AgentEngine *self, guint index)
{
    if (!self->focused || self->private_field || self->terminal || self->mode != NORMAL ||
        !self->corrections || index < self->correction_base ||
        index >= self->correction_base + self->correction_count ||
        !self->rime || g_strcmp0(self->correction_input, rime->get_input(self->rime)))
        return FALSE;
    PinyinCorrection *candidate = g_ptr_array_index(self->corrections,
                                                    index - self->correction_base);
    g_autofree gchar *text = g_strdup(candidate->text);
    g_autofree gchar *pinyin = g_strdup(raw_pinyin(self));
    rime->clear_composition(self->rime);
    clear_corrections(self);
    clear_prediction(self);
    hide_ui(IBUS_ENGINE(self));
    commit_normal(self, text, pinyin);
    return TRUE;
}

static gboolean accept_prediction(AgentEngine *self, guint index)
{
    if (!prediction_field(self) || !self->predictions || index >= self->predictions->len ||
        g_strcmp0(self->prediction_input, raw_pinyin(self)))
        return FALSE;
    g_autofree gchar *text = g_strdup(g_ptr_array_index(self->predictions, index));
    g_autofree gchar *pinyin = g_strdup(self->prediction_input);
    if (self->rime)
        rime->clear_composition(self->rime);
    clear_corrections(self);
    hide_ui(IBUS_ENGINE(self));
    commit_normal(self, text, pinyin);
    schedule_prediction(self, "", NULL, text);
    return TRUE;
}

static gboolean process_key(IBusEngine *engine, guint keyval, guint keycode, guint state)
{
    (void)keycode;
    AgentEngine *self = (AgentEngine *)engine;
    guint modifiers = state & SHORTCUT_MODIFIERS;
    gboolean release = state & IBUS_RELEASE_MASK;
    gboolean enter = keyval == IBUS_KEY_Return || keyval == IBUS_KEY_KP_Enter;
    gboolean modifier_key = keyval >= IBUS_KEY_Shift_L && keyval <= IBUS_KEY_Hyper_R;
    if (self->prediction_key_guard == keyval) {
        if (release)
            self->prediction_key_guard = 0;
        return TRUE;
    }
    if (!release && !modifier_key)
        self->prediction_key_guard = 0;
    if (self->enter_guard_until) {
        if (enter && release) {
            self->enter_guard_until = 0;
            return TRUE;
        }
        if (!release) {
            if (enter && !modifiers && g_get_monotonic_time() < self->enter_guard_until)
                return TRUE;
            self->enter_guard_until = 0;
        }
    }
    if (state & IBUS_FORWARD_MASK || self->private_field)
        return FALSE;

    gboolean language_handled;
    if (language_key(self, keyval, modifiers, release, &language_handled))
        return language_handled;

    guint lower_key = ibus_keyval_to_lower(keyval);
    if (modifiers == shortcut_modifiers && lower_key == shortcut_key && self->focused &&
        !self->terminal) {
        if (!release && self->mode == NORMAL)
            start_draft(self);
        return TRUE;
    }
    if (handle_capture_key(self, lower_key, modifiers, release))
        return TRUE;
    if (self->mode == NORMAL) {
        if (self->english)
            return FALSE;
        if (!release && !modifiers && keyval >= IBUS_KEY_1 && keyval <= IBUS_KEY_9 &&
            choose_correction(self, keyval - IBUS_KEY_1)) {
            self->prediction_key_guard = keyval;
            return TRUE;
        }
        gboolean choose_ai = (!modifiers && keyval == IBUS_KEY_Tab) ||
            (modifiers == IBUS_MOD1_MASK && keyval >= IBUS_KEY_1 && keyval <= IBUS_KEY_3);
        if (!release && choose_ai) {
            guint index = keyval == IBUS_KEY_Tab ? 0 : keyval - IBUS_KEY_1;
            if (accept_prediction(self, index)) {
                self->prediction_key_guard = keyval;
                return TRUE;
            }
        }
        if (!release && !modifier_key && continuing_prediction(self)) {
            clear_prediction(self);
            hide_ui(engine);
            if (!modifiers && keyval == IBUS_KEY_Escape)
                return TRUE;
        }
        if (self->status) {
            set_status(self, NULL);
            ibus_engine_hide_auxiliary_text(engine);
        }
        if (modifiers & (IBUS_MOD4_MASK | IBUS_SUPER_MASK | IBUS_HYPER_MASK | IBUS_META_MASK) ||
            !ensure_rime(self))
            return FALSE;
        g_autofree gchar *pinyin = prediction_enabled && prediction_field(self)
            ? g_strdup(raw_pinyin(self)) : NULL;
        gboolean handled = rime->process_key(self->rime, keyval, state & RIME_MODIFIERS);
        deliver_rime_commit(self, pinyin);
        if (rime->get_option(self->rime, "ascii_mode") != self->english)
            set_english(self, rime->get_option(self->rime, "ascii_mode"));
        show_composition(self);
        return handled;
    }
    if (release) {
        if (self->mode == DRAFT && self->rime) {
            rime->process_key(self->rime, keyval, state & RIME_MODIFIERS);
            deliver_rime_commit(self, NULL);
            show_composition(self);
        }
        return TRUE;
    }
    if (keyval == IBUS_KEY_Escape) {
        clear_mode(self);
        hide_ui(engine);
        return TRUE;
    }
    if (self->mode == DRAFT) {
        if (enter && modifiers == IBUS_CONTROL_MASK)
            start_request(self);
        else
            edit_draft(self, keyval, state, modifiers);
    } else if (self->mode == PREVIEW && !modifiers) {
        if (enter)
            confirm_preview(self);
        else if (keyval == IBUS_KEY_Page_Down || keyval == IBUS_KEY_Down)
            page_preview(self, TRUE);
        else if (keyval == IBUS_KEY_Page_Up || keyval == IBUS_KEY_Up)
            page_preview(self, FALSE);
    }
    return TRUE;
}

static void focus_in(IBusEngine *engine)
{
    AgentEngine *self = (AgentEngine *)engine;
    self->focused = TRUE;
    self->enter_guard_until = 0;
    self->prediction_key_guard = 0;
    self->capture_keys_down = 0;
    clear_shift(self);
    register_input_mode(self);
    if (!self->private_field && !self->terminal)
        ibus_engine_get_surrounding_text(engine, NULL, NULL, NULL);
}

static void reset(IBusEngine *engine)
{
    AgentEngine *self = (AgentEngine *)engine;
    clear_mode(self);
    g_string_truncate(self->recent_text, 0);
    clear_surrounding(self);
    hide_ui(engine);
}

static void focus_out(IBusEngine *engine)
{
    AgentEngine *self = (AgentEngine *)engine;
    self->focused = FALSE;
    self->enter_guard_until = 0;
    self->prediction_key_guard = 0;
    self->capture_keys_down = 0;
    reset(engine);
}

static void enable(IBusEngine *engine)
{
    AgentEngine *self = (AgentEngine *)engine;
    register_input_mode(self);
    if (!self->private_field && !self->terminal)
        ibus_engine_get_surrounding_text(engine, NULL, NULL, NULL);
}

static void set_content_type(IBusEngine *engine, guint purpose, guint hints)
{
    AgentEngine *self = (AgentEngine *)engine;
    gboolean private_field = purpose == IBUS_INPUT_PURPOSE_PASSWORD ||
        purpose == IBUS_INPUT_PURPOSE_PIN || (hints & IBUS_INPUT_HINT_PRIVATE);
    gboolean terminal = purpose == IBUS_INPUT_PURPOSE_TERMINAL;
    if (self->purpose != purpose || self->hints != hints) {
        self->purpose = purpose;
        self->hints = hints;
        self->terminal = terminal;
        self->private_field = private_field;
        reset(engine);
        if (!self->private_field && !self->terminal)
            ibus_engine_get_surrounding_text(engine, NULL, NULL, NULL);
    }
}

static void set_surrounding_text(IBusEngine *engine, IBusText *text, guint cursor, guint anchor)
{
    AgentEngine *self = (AgentEngine *)engine;
    if (self->private_field || self->terminal)
        return;
    const gchar *value = ibus_text_get_text(text);
    guint len = ibus_text_get_length(text);
    if (!value || cursor > len || anchor > len) {
        clear_surrounding(self);
        return;
    }
    g_autofree gchar *selection = NULL;
    if (cursor != anchor) {
        const gchar *first = g_utf8_offset_to_pointer(value, MIN(cursor, anchor));
        const gchar *last = g_utf8_offset_to_pointer(first, MAX(cursor, anchor) - MIN(cursor, anchor));
        if (last - first <= QUESTION_LIMIT)
            selection = g_strndup(first, last - first);
    }
    guint hash = g_str_hash(value);
    gboolean changed = !self->knows_surrounding || self->cursor != cursor || self->anchor != anchor ||
        self->surrounding_hash != hash || g_strcmp0(self->selection, selection);
    if (changed) {
        self->context_revision++;
        if (continuing_prediction(self)) {
            const gchar *end = g_utf8_offset_to_pointer(value, cursor);
            gsize expected = self->continuation_anchor ? strlen(self->continuation_anchor) : 0;
            /* The first surrounding update may be the application applying our own commit. */
            if (expected && cursor == anchor && (gsize)(end - value) >= expected &&
                memcmp(end - expected, self->continuation_anchor, expected) == 0) {
                g_clear_pointer(&self->continuation_anchor, g_free);
            } else {
                clear_prediction(self);
                g_string_truncate(self->recent_text, 0);
                hide_ui(engine);
            }
        }
    }
    self->knows_surrounding = TRUE;
    self->cursor = cursor;
    self->anchor = anchor;
    self->surrounding_hash = hash;
    g_free(self->selection);
    self->selection = g_steal_pointer(&selection);
}

static void navigate(IBusEngine *engine, gboolean forward)
{
    AgentEngine *self = (AgentEngine *)engine;
    if (self->mode == PREVIEW) {
        page_preview(self, forward);
    } else if ((self->mode == NORMAL || self->mode == DRAFT) && self->rime) {
        g_autofree gchar *pinyin = g_strdup(raw_pinyin(self));
        rime->process_key(self->rime, forward ? IBUS_KEY_Page_Down : IBUS_KEY_Page_Up, 0);
        deliver_rime_commit(self, pinyin);
        show_composition(self);
    }
}

static void page_up(IBusEngine *engine) { navigate(engine, FALSE); }
static void page_down(IBusEngine *engine) { navigate(engine, TRUE); }

static void set_cursor_location(IBusEngine *engine, gint x, gint y, gint w, gint h)
{
    candidate_popup_move(((AgentEngine *)engine)->popup, x, y, w, h);
}

static void popup_selected(gboolean ai, guint index, gpointer data)
{
    AgentEngine *self = data;
    if (!self->focused || self->private_field)
        return;
    if (ai) {
        accept_prediction(self, index);
    } else if (index == G_MAXUINT - 1 || index == G_MAXUINT) {
        navigate(IBUS_ENGINE(self), index == G_MAXUINT);
    } else if (choose_correction(self, index)) {
        return;
    } else if ((self->mode == NORMAL || self->mode == DRAFT) && self->rime) {
        g_autofree gchar *pinyin = g_strdup(raw_pinyin(self));
        if (rime->select_candidate_on_current_page(self->rime, index)) {
            deliver_rime_commit(self, pinyin);
            show_composition(self);
        }
    }
}

static void candidate_clicked(IBusEngine *engine, guint index, guint button, guint state)
{
    (void)state;
    AgentEngine *self = (AgentEngine *)engine;
    if (button != 1)
        return;
    /* Native IBus tables report absolute indices, including the placeholder
     * page used to expose Rime's previous-page control. Rime expects a
     * page-relative candidate index. */
    if (!self->popup && !self->fallback_predictions && self->rime &&
        (self->mode == NORMAL || self->mode == DRAFT)) {
        RIME_STRUCT(RimeContext, context);
        if (rime->get_context(self->rime, &context)) {
            guint offset = context.menu.page_no > 0 ? context.menu.page_size : 0;
            guint count = context.menu.num_candidates + self->correction_count;
            gboolean valid = index >= offset && index - offset < count;
            rime->free_context(&context);
            if (!valid)
                return;
            index -= offset;
        }
    }
    popup_selected(self->fallback_predictions, index, engine);
}

static void property_activate(IBusEngine *engine, const gchar *name, guint state)
{
    (void)state;
    AgentEngine *self = (AgentEngine *)engine;
    if (!strcmp(name, "InputMode") && self->focused && !self->private_field && self->mode == NORMAL)
        set_english(self, !self->english);
}

static void destroy(IBusObject *object)
{
    AgentEngine *self = (AgentEngine *)object;
    clear_mode(self);
    clear_surrounding(self);
    candidate_popup_free(self->popup);
    g_string_free(self->question, TRUE);
    g_string_free(self->recent_text, TRUE);
    if (self->rime)
        rime->destroy_session(self->rime);
    IBUS_OBJECT_CLASS(agent_engine_parent_class)->destroy(object);
}

static void agent_engine_class_init(AgentEngineClass *klass)
{
    IBusEngineClass *engine = IBUS_ENGINE_CLASS(klass);
    IBUS_OBJECT_CLASS(klass)->destroy = destroy;
    engine->process_key_event = process_key;
    engine->focus_in = focus_in;
    engine->focus_out = focus_out;
    engine->reset = reset;
    engine->enable = enable;
    engine->disable = focus_out;
    engine->set_content_type = set_content_type;
    engine->set_cursor_location = set_cursor_location;
    engine->set_surrounding_text = set_surrounding_text;
    engine->page_up = page_up;
    engine->page_down = page_down;
    engine->candidate_clicked = candidate_clicked;
    engine->property_activate = property_activate;
}

static void agent_engine_init(AgentEngine *self)
{
    self->question = g_string_new(NULL);
    self->recent_text = g_string_new(NULL);
    self->english = initial_english;
    if (popup_available)
        self->popup = candidate_popup_new(popup_selected, self);
}

static gboolean quit_loop(gpointer unused)
{
    (void)unused;
    ibus_quit();
    return G_SOURCE_REMOVE;
}

static void bus_disconnected(IBusBus *bus, gpointer unused)
{
    (void)bus;
    quit_loop(unused);
}

static gboolean read_shortcut(GKeyFile *settings, const gchar *name, guint *key, guint *modifiers)
{
    g_autofree gchar *value = g_key_file_get_string(settings, "ibus", name, NULL);
    return value && ibus_key_event_from_string(value, key, modifiers) && *key &&
        (*modifiers & (IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_SUPER_MASK)) &&
        !(*modifiers & ~SHORTCUT_MODIFIERS);
}

static void load_shortcut(void)
{
    g_autofree gchar *path = g_build_filename(g_get_user_config_dir(), "agent-ime", "settings.ini", NULL);
    g_autoptr(GKeyFile) settings = g_key_file_new();
    if (!g_key_file_load_from_file(settings, path, G_KEY_FILE_NONE, NULL))
        return;
    g_autofree gchar *input_mode = g_key_file_get_string(settings, "input", "mode", NULL);
    initial_english = input_mode && !g_ascii_strcasecmp(input_mode, "english");
    prediction_enabled = g_key_file_get_boolean(settings, "prediction", "enabled", NULL);
    if (g_key_file_has_key(settings, "correction", "enabled", NULL))
        correction_enabled = g_key_file_get_boolean(settings, "correction", "enabled", NULL);
    gint delay = g_key_file_get_integer(settings, "prediction", "delay_ms", NULL);
    if (delay >= 250 && delay <= 5000)
        prediction_delay_ms = delay;
    guint key, modifiers;
    if (read_shortcut(settings, "shortcut", &key, &modifiers)) {
        shortcut_key = ibus_keyval_to_lower(key);
        shortcut_modifiers = modifiers;
    }
    for (guint i = 0; i < G_N_ELEMENTS(capture_shortcuts); i++) {
        CaptureShortcut *shortcut = &capture_shortcuts[i];
        if (read_shortcut(settings, shortcut->setting, &key, &modifiers)) {
            gboolean ai_selection = modifiers == IBUS_MOD1_MASK && key >= IBUS_KEY_1 && key <= IBUS_KEY_3;
            gboolean submit_advice = modifiers == IBUS_CONTROL_MASK &&
                (key == IBUS_KEY_Return || key == IBUS_KEY_KP_Enter);
            if (!ai_selection && !submit_advice) {
                shortcut->key = ibus_keyval_to_lower(key);
                shortcut->modifiers = modifiers;
            }
        }
    }
}

int main(int argc, char **argv)
{
    gboolean register_component = argc > 1 && !strcmp(argv[1], "--register");
    if (register_component) {
        argc--;
        argv++;
    }
    g_autofree gchar *data_dir = g_build_filename(g_get_user_data_dir(), "agent-ime", "rime", NULL);
    if (g_mkdir_with_parents(data_dir, 0700) != 0) {
        g_printerr("Cannot create Xiaodeng IME Rime data directory.\n");
        return 1;
    }
    ibus_init();
    /* Wayland compositors own global window placement. Let the IBus panel
     * render candidates rather than positioning an independent GTK window.
     * Check the session too: an engine may inherit an Xwayland GDK backend. */
    gboolean gtk_available = gtk_init_check(&argc, &argv);
    popup_available = gtk_available &&
        GDK_IS_X11_DISPLAY(gdk_display_get_default()) &&
        g_strcmp0(g_getenv("XDG_SESSION_TYPE"), "wayland") != 0;
    load_shortcut();
    IBusBus *bus = ibus_bus_new();
    if (!ibus_bus_is_connected(bus)) {
        g_printerr("Cannot connect to IBus.\n");
        g_object_unref(bus);
        return 1;
    }
    rime = rime_get_api();
    RIME_STRUCT(RimeTraits, traits);
    const gchar *shared_data = g_getenv("AGENT_IME_RIME_DATA");
    traits.shared_data_dir = shared_data && *shared_data ? shared_data : AGENT_IME_RIME_DATA_DIR;
    traits.user_data_dir = data_dir;
    traits.distribution_name = "小灯输入法";
    traits.distribution_code_name = ENGINE_NAME;
    traits.distribution_version = "0.1.10";
    traits.app_name = "rime.agent-ime";
    traits.log_dir = data_dir;
    traits.min_log_level = 2;
    rime->setup(&traits);
    rime->initialize(&traits);
    if (rime->start_maintenance(False))
        rime->join_maintenance_thread();
    if (correction_enabled)
        corrector = pinyin_corrector_new(rime, traits.shared_data_dir);

    IBusFactory *factory = ibus_factory_new(ibus_bus_get_connection(bus));
    ibus_factory_add_engine(factory, ENGINE_NAME, agent_engine_get_type());
    guint acquired = ibus_bus_request_name(bus, BUS_NAME, IBUS_BUS_NAME_FLAG_DO_NOT_QUEUE);
    if (acquired == IBUS_BUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
        if (register_component) {
            IBusComponent *component = ibus_component_new(BUS_NAME,
                "Xiaodeng IME with Chinese and English input", "0.1.10", "GPL-3.0-or-later",
                "hahaha797", "https://github.com/hahaha797/agent-ime", "", "");
            ibus_component_add_engine(component, ibus_engine_desc_new(ENGINE_NAME,
                "小灯输入法", "中英文输入、离线拼音纠错和智能建议", "zh_CN",
                "GPL-3.0-or-later", "hahaha797", "ibus-keyboard", "default"));
            gboolean registered = ibus_bus_register_component(bus, component);
            g_object_unref(component);
            if (!registered)
                g_printerr("Cannot dynamically register Xiaodeng IME.\n");
        }
        g_signal_connect(bus, "disconnected", G_CALLBACK(bus_disconnected), NULL);
        g_unix_signal_add(SIGTERM, quit_loop, NULL);
        g_unix_signal_add(SIGINT, quit_loop, NULL);
        ibus_main();
    } else {
        g_printerr("Cannot register Xiaodeng IME with IBus.\n");
    }
    g_object_unref(factory);
    g_object_unref(bus);
    g_clear_handle_id(&learning_idle, g_source_remove);
    g_clear_handle_id(&learning_deadline, g_source_remove);
    if (learning_process) {
        g_subprocess_force_exit(learning_process);
        g_clear_object(&learning_process);
    }
    g_queue_clear_full(&pending_learning, g_free);
    pinyin_corrector_free(corrector);
    rime->finalize();
    return acquired == IBUS_BUS_REQUEST_NAME_REPLY_PRIMARY_OWNER ? 0 : 1;
}
