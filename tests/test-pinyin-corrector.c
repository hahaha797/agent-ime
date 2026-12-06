#define _POSIX_C_SOURCE 200809L

#include "pinyin-corrector.h"

#include <glib/gstdio.h>
#include <locale.h>
#include <string.h>

static RimeApi *api;
static RimeApi observed_api;
static PinyinCorrector *corrector;
static gchar *temporary_data;
static guint shadow_commits;
static RimeSessionId shadow_session;

static RimeSessionId observe_create_session(void)
{
    shadow_session = api->create_session();
    return shadow_session;
}

static Bool observe_get_commit(RimeSessionId session, RimeCommit *commit)
{
    Bool committed = api->get_commit(session, commit);
    if (committed)
        shadow_commits++;
    return committed;
}

static Bool observe_process_key(RimeSessionId session, int keycode, int modifiers)
{
    Bool handled = api->process_key(session, keycode, modifiers);
    RIME_STRUCT(RimeCommit, commit);
    Bool committed = api->get_commit(session, &commit);
    if (committed)
        api->free_commit(&commit);
    g_assert_false(committed);
    return handled;
}

static Bool forbidden_commit(RimeSessionId session)
{
    (void)session;
    g_error("A correction probe must never commit to Rime or learn a word");
    return False;
}

static Bool forbidden_selection(RimeSessionId session, size_t index)
{
    (void)session;
    (void)index;
    g_error("A correction probe must read the preview without selecting a candidate");
    return False;
}

static void remove_tree(const gchar *path)
{
    GDir *directory = g_dir_open(path, 0, NULL);
    if (!directory)
        return;
    const gchar *name;
    while ((name = g_dir_read_name(directory))) {
        g_autofree gchar *child = g_build_filename(path, name, NULL);
        if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
            remove_tree(child);
        else
            g_unlink(child);
    }
    g_dir_close(directory);
    g_rmdir(path);
}

static void expect_correction(const gchar *input, const gchar *text, const gchar *pinyin)
{
    g_autoptr(GPtrArray) corrections = pinyin_corrector_query(corrector, input, 0);
    g_assert_cmpuint(corrections->len, <=, 2);
    gboolean found = FALSE;
    for (guint i = 0; i < corrections->len; i++) {
        PinyinCorrection *entry = g_ptr_array_index(corrections, i);
        g_test_message("%s -> %s (%s)", input, entry->text, entry->pinyin);
        if (!strcmp(entry->text, text) && !strcmp(entry->pinyin, pinyin))
            found = TRUE;
    }
    g_assert_true(found);
}

static void test_edit_kinds(void)
{
    expect_correction("nihap", "你好", "nihao");
    expect_correction("nihso", "你好", "nihao");
    expect_correction("nihaoo", "你好", "nihao");
    expect_correction("zhongguoo", "中国", "zhongguo");
    expect_correction("woainii", "我爱你", "woaini");
    expect_correction("niho", "你好", "nihao");
}

static void test_full_baseline_deduplication(void)
{
    const gchar *already_full[] = {"nihoa", "nhao"};
    for (guint i = 0; i < G_N_ELEMENTS(already_full); i++) {
        g_autoptr(GPtrArray) entries = pinyin_corrector_query(corrector, already_full[i], 2);
        for (guint j = 0; j < entries->len; j++) {
            PinyinCorrection *entry = g_ptr_array_index(entries, j);
            g_assert_cmpstr(entry->text, !=, "你好");
        }
    }
    /* Its ordinary 我爱你 candidate covers a prefix, leaving an i. */
    expect_correction("woainii", "我爱你", "woaini");
}

static void test_exact_spellings(void)
{
    const gchar *inputs[] = {"nihao", "niao", "zhongguo", "woaini", "xianzai"};
    for (guint i = 0; i < G_N_ELEMENTS(inputs); i++) {
        g_autoptr(GPtrArray) corrections = pinyin_corrector_query(corrector, inputs[i], 2);
        g_assert_cmpuint(corrections->len, ==, 0);
    }
}

static void test_boundaries(void)
{
    const gchar *inputs[] = {NULL, "", "abc", "NIHAO", "ni hao", "ni'hao", "你好",
        "nihao1", "nihao\n", "abcdefghijklmnopqrstuvwxyzabcdefg"};
    for (guint i = 0; i < G_N_ELEMENTS(inputs); i++) {
        g_autoptr(GPtrArray) corrections = pinyin_corrector_query(corrector, inputs[i], 2);
        g_assert_cmpuint(corrections->len, ==, 0);
    }
    g_autoptr(GPtrArray) absent = pinyin_corrector_query(NULL, "nihap", 2);
    g_assert_cmpuint(absent->len, ==, 0);
    g_assert_null(pinyin_corrector_new(NULL, "/missing"));
    g_assert_null(pinyin_corrector_new(api, "/path/that/does/not/exist"));
    g_autoptr(GPtrArray) limited = pinyin_corrector_query(corrector, "nihap", 1);
    g_assert_cmpuint(limited->len, ==, 1);
    g_autoptr(GPtrArray) too_many_errors = pinyin_corrector_query(corrector, "zzzzzzzzzzzz", 2);
    g_assert_cmpuint(too_many_errors->len, ==, 0);
}

static void test_normal_session_unchanged(void)
{
    RimeSessionId normal = api->create_session();
    g_assert_true(api->select_schema(normal, "luna_pinyin_simp"));
    g_assert_false(api->get_option(normal, "_no_learning"));
    for (const gchar *p = "nihao"; *p; p++)
        g_assert_true(api->process_key(normal, *p, 0));
    RIME_STRUCT(RimeContext, before);
    g_assert_true(api->get_context(normal, &before));
    expect_correction("nihap", "你好", "nihao");
    expect_correction("zhongguoo", "中国", "zhongguo");
    RIME_STRUCT(RimeContext, after);
    g_assert_true(api->get_context(normal, &after));
    g_assert_cmpstr(api->get_input(normal), ==, "nihao");
    g_assert_cmpstr(before.composition.preedit, ==, after.composition.preedit);
    g_assert_cmpint(before.menu.num_candidates, ==, after.menu.num_candidates);
    for (gint i = 0; i < before.menu.num_candidates; i++)
        g_assert_cmpstr(before.menu.candidates[i].text, ==, after.menu.candidates[i].text);
    g_assert_false(api->get_option(normal, "_no_learning"));
    api->free_context(&before);
    api->free_context(&after);
    api->destroy_session(normal);
}

static GHashTable *database_snapshot(void)
{
    GHashTable *snapshot = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_autofree gchar *path = g_build_filename(temporary_data, "luna_pinyin.userdb", NULL);
    GDir *directory = g_dir_open(path, 0, NULL);
    g_assert_nonnull(directory);
    const gchar *name;
    while ((name = g_dir_read_name(directory))) {
        g_autofree gchar *file = g_build_filename(path, name, NULL);
        gchar *contents;
        gsize length;
        if (!g_file_test(file, G_FILE_TEST_IS_REGULAR))
            continue;
        g_assert_true(g_file_get_contents(file, &contents, &length, NULL));
        gchar *digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (guchar *)contents, length);
        g_hash_table_insert(snapshot, g_strdup(name), digest);
        g_free(contents);
    }
    g_dir_close(directory);
    g_assert_cmpuint(g_hash_table_size(snapshot), >, 0);
    return snapshot;
}

static void test_no_learning(void)
{
    GHashTable *before = database_snapshot();
    for (guint i = 0; i < 16; i++) {
        g_autoptr(GPtrArray) entries = pinyin_corrector_query(corrector, "nihaoo", 2);
        g_assert_cmpuint(entries->len, >, 0);
    }
    RIME_STRUCT(RimeCommit, commit);
    g_assert_false(api->get_commit(shadow_session, &commit));
    g_assert_cmpuint(shadow_commits, ==, 0);
    GHashTable *after = database_snapshot();
    g_assert_cmpuint(g_hash_table_size(before), ==, g_hash_table_size(after));
    GHashTableIter iterator;
    gpointer key, value;
    g_hash_table_iter_init(&iterator, before);
    while (g_hash_table_iter_next(&iterator, &key, &value))
        g_assert_cmpstr(value, ==, g_hash_table_lookup(after, key));
    g_hash_table_unref(before);
    g_hash_table_unref(after);
}

static void test_speed(void)
{
    const gchar *inputs[] = {"nihap", "nihso", "nihaoo", "zhongguoo", "woainii", "nhao", "niho", "nihoa"};
    gint64 started = g_get_monotonic_time();
    for (guint i = 0; i < 64; i++) {
        g_autoptr(GPtrArray) corrections = pinyin_corrector_query(corrector,
            inputs[i % G_N_ELEMENTS(inputs)], 2);
        g_assert_cmpuint(corrections->len, <=, 2);
    }
    gint64 elapsed = g_get_monotonic_time() - started;
    g_test_message("64 uncached queries: %.1f ms; mean %.2f ms", elapsed / 1000.0, elapsed / 64000.0);
    g_assert_cmpint(elapsed, <, 5 * G_USEC_PER_SEC);
}

int main(int argc, char **argv)
{
    setlocale(LC_ALL, "");
    g_test_init(&argc, &argv, NULL);
    const gchar *shared = g_getenv("AGENT_IME_TEST_RIME_DATA");
    if (!shared || !*shared)
        shared = g_getenv("AGENT_IME_RIME_DATA");
    if (!shared || !*shared)
        shared = "/usr/share/rime-data";
    temporary_data = g_dir_make_tmp("agent-ime-corrector-test-XXXXXX", NULL);
    g_assert_nonnull(temporary_data);
    g_autofree gchar *defaults = g_build_filename(temporary_data, "default.custom.yaml", NULL);
    g_assert_true(g_file_set_contents(defaults,
        "patch:\n  schema_list:\n    - schema: luna_pinyin_simp\n", -1, NULL));
    g_autofree gchar *schema = g_build_filename(temporary_data, "luna_pinyin_simp.custom.yaml", NULL);
    g_assert_true(g_file_set_contents(schema,
        "patch:\n  translator/enable_correction: false\n", -1, NULL));
    api = rime_get_api();
    RIME_STRUCT(RimeTraits, traits);
    traits.shared_data_dir = shared;
    traits.user_data_dir = temporary_data;
    traits.log_dir = temporary_data;
    traits.app_name = "rime.agent-ime-corrector-test";
    traits.min_log_level = 2;
    api->setup(&traits);
    api->initialize(&traits);
    if (api->start_maintenance(True))
        api->join_maintenance_thread();
    gint64 started = g_get_monotonic_time();
    observed_api = *api;
    observed_api.create_session = observe_create_session;
    observed_api.get_commit = observe_get_commit;
    observed_api.process_key = observe_process_key;
    observed_api.commit_composition = forbidden_commit;
    observed_api.select_candidate = forbidden_selection;
    observed_api.select_candidate_on_current_page = forbidden_selection;
    corrector = pinyin_corrector_new(&observed_api, shared);
    g_assert_nonnull(corrector);
    g_test_message("index load: %.1f ms", (g_get_monotonic_time() - started) / 1000.0);
    g_test_add_func("/corrector/edits", test_edit_kinds);
    g_test_add_func("/corrector/exact", test_exact_spellings);
    g_test_add_func("/corrector/full-baseline-deduplication", test_full_baseline_deduplication);
    g_test_add_func("/corrector/boundaries", test_boundaries);
    g_test_add_func("/corrector/normal-session", test_normal_session_unchanged);
    g_test_add_func("/corrector/no-learning", test_no_learning);
    g_test_add_func("/corrector/speed", test_speed);
    gint result = g_test_run();
    pinyin_corrector_free(corrector);
    api->finalize();
    remove_tree(temporary_data);
    g_free(temporary_data);
    return result;
}
