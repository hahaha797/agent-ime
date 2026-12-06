#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <ibus.h>
#include <rime_api.h>
#include <signal.h>
#include <string.h>
#include <gtk/gtk.h>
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

#define SHORTCUT_MODIFIERS (IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_SHIFT_MASK | \
                            IBUS_MOD4_MASK | IBUS_SUPER_MASK | IBUS_HYPER_MASK | IBUS_META_MASK)
#define RIME_MODIFIERS (IBUS_SHIFT_MASK | IBUS_LOCK_MASK | IBUS_CONTROL_MASK | \
                        IBUS_MOD1_MASK | IBUS_RELEASE_MASK)

typedef enum { NORMAL, DRAFT, WAITING, PREVIEW } AgentMode;

typedef struct {
    IBusEngine parent;
    RimeSessionId rime;
    gboolean focused;
    gint64 enter_guard_until;
    gboolean private_field;
    gboolean terminal;
    guint purpose;
    guint hints;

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
    guint prediction_key_guard;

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
static gboolean prediction_enabled = FALSE;
static guint prediction_delay_ms = 500;
static gboolean popup_available;
static gboolean correction_enabled = TRUE;
static PinyinCorrector *corrector;

static const gchar *backend_path(void)
{
    const gchar *path = g_getenv("AGENT_IME_BACKEND");
    return path && *path ? path : AGENT_IME_BACKEND_PATH;
}

static void show_composition(AgentEngine *self);
static void popup_selected(gboolean ai, guint index, gpointer data);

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
}

static gboolean ensure_rime(AgentEngine *self)
{
    if (!self->rime || !rime->find_session(self->rime)) {
        self->rime = rime->create_session();
        if (self->rime && !rime->select_schema(self->rime, "luna_pinyin_simp")) {
            rime->destroy_session(self->rime);
            self->rime = 0;
        }
    }
    return self->rime != 0;
}

static void hide_ui(IBusEngine *engine)
{
    candidate_popup_hide(((AgentEngine *)engine)->popup);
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
    clear_corrections(self);
    clear_prediction(self);
    clear_request(self);
    self->mode = NORMAL;
    self->target_known = FALSE;
    g_string_truncate(self->question, 0);
    g_clear_pointer(&self->status, g_free);
    g_clear_pointer(&self->preview, g_ptr_array_unref);
    g_clear_pointer(&self->insertion, g_free);
    if (self->rime)
        rime->clear_composition(self->rime);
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

static void append_question(AgentEngine *self, const gchar *text)
{
    if (strlen(text) > QUESTION_LIMIT - self->question->len) {
        set_status(self, "问题太长，请缩短后再试");
        return;
    }
    g_string_append(self->question, text);
}

static void deliver_rime_commit(AgentEngine *self)
{
    RIME_STRUCT(RimeCommit, commit);
    if (!self->rime || !rime->get_commit(self->rime, &commit))
        return;
    if (commit.text) {
        if (self->mode == DRAFT)
            append_question(self, commit.text);
        else
            ibus_engine_commit_text(IBUS_ENGINE(self), ibus_text_new_from_string(commit.text));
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
                if (*text && g_utf8_strlen(text, -1) <= 40 &&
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
    if (!self->focused || self->mode != NORMAL || self->private_field || self->terminal)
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

static void update_prediction(AgentEngine *self, const RimeContext *context)
{
    const gchar *input = self->rime ? rime->get_input(self->rime) : NULL;
    if (self->mode != NORMAL || !input || !*input || context->menu.num_candidates <= 0) {
        clear_prediction(self);
        return;
    }
    if (!g_strcmp0(input, self->prediction_input))
        return;
    clear_prediction(self);
    self->prediction_input = g_strdup(input);
    if (!prediction_enabled) {
        self->prediction_status = g_strdup("AI 预测已关闭");
        return;
    }
    if (self->terminal || self->private_field) {
        self->prediction_status = g_strdup("此输入框不启用 AI 预测");
        return;
    }
    g_autofree gchar *default_config = g_build_filename(
        g_get_user_config_dir(), "agent-ime", "config.json", NULL);
    const gchar *config = g_getenv("AGENT_IME_CONFIG");
    if (!g_file_test(config ? config : default_config, G_FILE_TEST_IS_REGULAR)) {
        self->prediction_status = g_strdup("未配置 AI · 运行 agent-ime --configure");
        return;
    }
    if (strlen(input) > 256) {
        self->prediction_status = g_strdup("拼音过长，请先选字");
        return;
    }
    GString *payload = g_string_new("{\"pinyin\":");
    append_json_string(payload, input);
    g_string_append(payload, ",\"context\":\"\",\"candidates\":[");
    for (gint i = 0; i < MIN(context->menu.num_candidates, 5); i++) {
        if (i)
            g_string_append_c(payload, ',');
        append_json_string(payload, context->menu.candidates[i].text);
    }
    g_string_append(payload, "]}");
    self->prediction_payload = g_string_free(payload, FALSE);
    self->prediction_status = g_strdup("稍候预测…");
    self->prediction_delay = g_timeout_add_full(G_PRIORITY_DEFAULT, prediction_delay_ms,
        start_prediction, g_object_ref(self), g_object_unref);
}

static void update_corrections(AgentEngine *self, const RimeContext *context)
{
    const RimeMenu *menu = &context->menu;
    const gchar *input = self->rime ? rime->get_input(self->rime) : NULL;
    self->correction_count = 0;
    if (!correction_enabled || !corrector || self->mode != NORMAL || !self->focused ||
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

static void show_rime_candidates(AgentEngine *self, const RimeContext *context)
{
    IBusEngine *engine = IBUS_ENGINE(self);
    const RimeMenu *menu = &context->menu;
    update_corrections(self, context);
    guint total = menu->num_candidates + self->correction_count;
    update_prediction(self, context);
    if (!self->popup) {
        show_fallback_candidates(engine, context);
        if (self->mode == NORMAL && menu->num_candidates > 0) {
            g_autofree gchar *line = self->predictions && self->predictions->len
                ? g_strdup_printf("AI · Tab %s", (gchar *)g_ptr_array_index(self->predictions, 0))
                : g_strdup(self->prediction_status ? self->prediction_status : "AI 预测已关闭");
            show_auxiliary(self, line);
        } else if (self->mode == NORMAL) {
            ibus_engine_hide_auxiliary_text(engine);
        }
        return;
    }
    ibus_engine_hide_lookup_table(engine);
    if (!self->focused || !total) {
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
        self->predictions ? self->predictions->len : 0, status,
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
    deliver_rime_commit(self);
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
        deliver_rime_commit(self);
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
    rime->clear_composition(self->rime);
    clear_corrections(self);
    clear_prediction(self);
    hide_ui(IBUS_ENGINE(self));
    ibus_engine_commit_text(IBUS_ENGINE(self), ibus_text_new_from_string(text));
    return TRUE;
}

static gboolean process_key(IBusEngine *engine, guint keyval, guint keycode, guint state)
{
    (void)keycode;
    AgentEngine *self = (AgentEngine *)engine;
    guint modifiers = state & SHORTCUT_MODIFIERS;
    gboolean release = state & IBUS_RELEASE_MASK;
    gboolean enter = keyval == IBUS_KEY_Return || keyval == IBUS_KEY_KP_Enter;
    if (self->prediction_key_guard == keyval) {
        if (release)
            self->prediction_key_guard = 0;
        return TRUE;
    }
    if (!release)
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

    if (modifiers == shortcut_modifiers && ibus_keyval_to_lower(keyval) == shortcut_key &&
        self->focused && !self->terminal) {
        if (!release && self->mode == NORMAL)
            start_draft(self);
        return TRUE;
    }
    if (self->mode == NORMAL) {
        if (!release && !modifiers && keyval >= IBUS_KEY_1 && keyval <= IBUS_KEY_9 &&
            choose_correction(self, keyval - IBUS_KEY_1)) {
            self->prediction_key_guard = keyval;
            return TRUE;
        }
        if (!release && self->predictions && self->predictions->len &&
            ((!modifiers && keyval == IBUS_KEY_Tab) ||
             (modifiers == IBUS_MOD1_MASK && keyval >= IBUS_KEY_1 && keyval <= IBUS_KEY_3))) {
            guint index = keyval == IBUS_KEY_Tab ? 0 : keyval - IBUS_KEY_1;
            if (index < self->predictions->len) {
                self->prediction_key_guard = keyval;
                popup_selected(TRUE, index, self);
                return TRUE;
            }
        }
        if (self->status) {
            set_status(self, NULL);
            ibus_engine_hide_auxiliary_text(engine);
        }
        if (modifiers & (IBUS_MOD4_MASK | IBUS_SUPER_MASK | IBUS_HYPER_MASK | IBUS_META_MASK) ||
            !ensure_rime(self))
            return FALSE;
        gboolean handled = rime->process_key(self->rime, keyval, state & RIME_MODIFIERS);
        deliver_rime_commit(self);
        show_composition(self);
        return handled;
    }
    if (release) {
        if (self->mode == DRAFT && self->rime) {
            rime->process_key(self->rime, keyval, state & RIME_MODIFIERS);
            deliver_rime_commit(self);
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
    if (!self->private_field && !self->terminal)
        ibus_engine_get_surrounding_text(engine, NULL, NULL, NULL);
}

static void reset(IBusEngine *engine)
{
    AgentEngine *self = (AgentEngine *)engine;
    clear_mode(self);
    clear_surrounding(self);
    hide_ui(engine);
}

static void focus_out(IBusEngine *engine)
{
    AgentEngine *self = (AgentEngine *)engine;
    self->focused = FALSE;
    self->enter_guard_until = 0;
    self->prediction_key_guard = 0;
    reset(engine);
}

static void enable(IBusEngine *engine)
{
    AgentEngine *self = (AgentEngine *)engine;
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
    if (!self->knows_surrounding || self->cursor != cursor || self->anchor != anchor ||
        self->surrounding_hash != hash || g_strcmp0(self->selection, selection))
        self->context_revision++;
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
        rime->process_key(self->rime, forward ? IBUS_KEY_Page_Down : IBUS_KEY_Page_Up, 0);
        deliver_rime_commit(self);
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
        if (self->mode != NORMAL || !self->predictions || index >= self->predictions->len ||
            g_strcmp0(self->prediction_input, rime->get_input(self->rime)))
            return;
        g_autofree gchar *text = g_strdup(g_ptr_array_index(self->predictions, index));
        rime->clear_composition(self->rime);
        clear_corrections(self);
        clear_prediction(self);
        hide_ui(IBUS_ENGINE(self));
        ibus_engine_commit_text(IBUS_ENGINE(self), ibus_text_new_from_string(text));
    } else if (index == G_MAXUINT - 1 || index == G_MAXUINT) {
        navigate(IBUS_ENGINE(self), index == G_MAXUINT);
    } else if (choose_correction(self, index)) {
        return;
    } else if ((self->mode == NORMAL || self->mode == DRAFT) && self->rime &&
               rime->select_candidate_on_current_page(self->rime, index)) {
        deliver_rime_commit(self);
        show_composition(self);
    }
}

static void candidate_clicked(IBusEngine *engine, guint index, guint button, guint state)
{
    (void)state;
    if (button == 1)
        popup_selected(FALSE, index, engine);
}

static void destroy(IBusObject *object)
{
    AgentEngine *self = (AgentEngine *)object;
    clear_mode(self);
    clear_surrounding(self);
    candidate_popup_free(self->popup);
    g_string_free(self->question, TRUE);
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
}

static void agent_engine_init(AgentEngine *self)
{
    self->question = g_string_new(NULL);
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

static void load_shortcut(void)
{
    g_autofree gchar *path = g_build_filename(g_get_user_config_dir(), "agent-ime", "settings.ini", NULL);
    g_autoptr(GKeyFile) settings = g_key_file_new();
    if (!g_key_file_load_from_file(settings, path, G_KEY_FILE_NONE, NULL))
        return;
    prediction_enabled = g_key_file_get_boolean(settings, "prediction", "enabled", NULL);
    if (g_key_file_has_key(settings, "correction", "enabled", NULL))
        correction_enabled = g_key_file_get_boolean(settings, "correction", "enabled", NULL);
    gint delay = g_key_file_get_integer(settings, "prediction", "delay_ms", NULL);
    if (delay >= 250 && delay <= 5000)
        prediction_delay_ms = delay;
    g_autofree gchar *value = g_key_file_get_string(settings, "ibus", "shortcut", NULL);
    guint key, modifiers;
    if (value && ibus_key_event_from_string(value, &key, &modifiers) && key &&
        (modifiers & (IBUS_CONTROL_MASK | IBUS_MOD1_MASK | IBUS_SUPER_MASK)) &&
        !(modifiers & ~SHORTCUT_MODIFIERS)) {
        shortcut_key = ibus_keyval_to_lower(key);
        shortcut_modifiers = modifiers;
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
        g_printerr("Cannot create Agent IME Rime data directory.\n");
        return 1;
    }
    ibus_init();
    popup_available = gtk_init_check(&argc, &argv);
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
    traits.distribution_name = "Agent IME";
    traits.distribution_code_name = ENGINE_NAME;
    traits.distribution_version = "0.1";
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
                "Offline Pinyin with AI predictions", "0.1.3", "GPL-3.0-or-later",
                "hahaha797", "https://github.com/hahaha797/agent-ime", "", "");
            ibus_component_add_engine(component, ibus_engine_desc_new(ENGINE_NAME,
                "智能建议拼音", "双行候选：普通拼音和 AI 预测", "zh_CN",
                "GPL-3.0-or-later", "hahaha797", "ibus-keyboard", "default"));
            gboolean registered = ibus_bus_register_component(bus, component);
            g_object_unref(component);
            if (!registered)
                g_printerr("Cannot dynamically register Agent IME.\n");
        }
        g_signal_connect(bus, "disconnected", G_CALLBACK(bus_disconnected), NULL);
        g_unix_signal_add(SIGTERM, quit_loop, NULL);
        g_unix_signal_add(SIGINT, quit_loop, NULL);
        ibus_main();
    } else {
        g_printerr("Cannot register Agent IME with IBus.\n");
    }
    g_object_unref(factory);
    g_object_unref(bus);
    pinyin_corrector_free(corrector);
    rime->finalize();
    return acquired == IBUS_BUS_REQUEST_NAME_REPLY_PRIMARY_OWNER ? 0 : 1;
}
