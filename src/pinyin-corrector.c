#define _POSIX_C_SOURCE 200809L

#include "pinyin-corrector.h"

#include <glib/gstdio.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PINYIN_MAX_INPUT 32
#define PINYIN_MIN_INPUT 4
#define MAX_WORD_CHARS 6
#define MAX_READINGS 4
#define MAX_COMBINATIONS 32
#define MIN_WORD_FREQUENCY 500
#define MAX_RIME_QUERIES 12

struct _PinyinCorrector {
    RimeApi *api;
    RimeSessionId session;
    GHashTable *syllables;
    GHashTable *words;
};

typedef struct {
    guint64 frequency;
} WordEntry;

typedef struct {
    gchar *code;
    double weight;
} Reading;

typedef struct {
    gchar *pinyin;
    guint cost;
    guint64 frequency;
} Match;

typedef struct {
    PinyinCorrector *corrector;
    GPtrArray *readings[MAX_WORD_CHARS];
    guint chars;
    guint combinations;
    guint64 frequency;
    GString *code;
} WordBuilder;

static gboolean is_pinyin(const gchar *text, gsize minimum, gsize maximum)
{
    if (!text)
        return FALSE;
    gsize length = strlen(text);
    if (length < minimum || length > maximum)
        return FALSE;
    for (const gchar *p = text; *p; p++)
        if (*p < 'a' || *p > 'z')
            return FALSE;
    return TRUE;
}

static void correction_free(gpointer data)
{
    PinyinCorrection *correction = data;
    g_free(correction->text);
    g_free(correction->pinyin);
    g_free(correction);
}

static void match_free(gpointer data)
{
    Match *match = data;
    g_free(match->pinyin);
    g_free(match);
}

static void reading_free(gpointer data)
{
    Reading *reading = data;
    g_free(reading->code);
    g_free(reading);
}

static gboolean read_characters(PinyinCorrector *self, const gchar *path,
                                GHashTable *characters)
{
    FILE *file = g_fopen(path, "r");
    if (!file)
        return FALSE;
    gchar *line = NULL;
    size_t capacity = 0;
    while (getline(&line, &capacity, file) >= 0) {
        gchar *tab = strchr(line, '\t');
        if (!tab)
            continue;
        *tab++ = '\0';
        if (!g_utf8_validate(line, -1, NULL) || g_utf8_strlen(line, -1) != 1)
            continue;
        gchar *end = strchr(tab, '\t');
        double reading_weight = 1.0;
        if (end) {
            *end = '\0';
            gchar *weight_end;
            double weight = g_ascii_strtod(end + 1, &weight_end);
            /* The dictionary retains historical 0% readings (e.g. 我=e,
             * 啊=o). They must not make a typo look like an exact word. */
            if (weight_end != end + 1 && *weight_end == '%' && weight <= 0)
                continue;
            if (weight_end != end + 1 && *weight_end == '%' && weight <= 100)
                reading_weight = weight / 100.0;
        }
        g_strstrip(tab);
        if (!is_pinyin(tab, 1, 8))
            continue;
        g_hash_table_add(self->syllables, g_strdup(tab));
        gpointer key = GUINT_TO_POINTER(g_utf8_get_char(line));
        GPtrArray *readings = g_hash_table_lookup(characters, key);
        if (!readings) {
            readings = g_ptr_array_new_with_free_func(reading_free);
            g_hash_table_insert(characters, key, readings);
        }
        gboolean duplicate = FALSE;
        for (guint i = 0; i < readings->len; i++) {
            Reading *reading = g_ptr_array_index(readings, i);
            if (!strcmp(reading->code, tab)) {
                reading->weight = MAX(reading->weight, reading_weight);
                duplicate = TRUE;
                break;
            }
        }
        if (readings->len < MAX_READINGS && !duplicate) {
            Reading *reading = g_new0(Reading, 1);
            reading->code = g_strdup(tab);
            reading->weight = reading_weight;
            g_ptr_array_add(readings, reading);
        }
    }
    gboolean success = !ferror(file) && g_hash_table_size(characters) > 0;
    free(line);
    fclose(file);
    return success;
}

static void add_word_reading(WordBuilder *builder, guint position, double weight)
{
    if (builder->combinations >= MAX_COMBINATIONS)
        return;
    if (position == builder->chars) {
        builder->combinations++;
        guint64 frequency = (guint64)(builder->frequency * weight);
        if (frequency < MIN_WORD_FREQUENCY)
            return;
        WordEntry *entry = g_hash_table_lookup(builder->corrector->words, builder->code->str);
        if (!entry) {
            entry = g_new0(WordEntry, 1);
            g_hash_table_insert(builder->corrector->words, g_strdup(builder->code->str), entry);
        }
        entry->frequency = MAX(entry->frequency, frequency);
        return;
    }
    GPtrArray *readings = builder->readings[position];
    for (guint i = 0; i < readings->len && builder->combinations < MAX_COMBINATIONS; i++) {
        gsize before = builder->code->len;
        const Reading *reading = g_ptr_array_index(readings, i);
        if (before + strlen(reading->code) > PINYIN_MAX_INPUT)
            continue;
        g_string_append(builder->code, reading->code);
        add_word_reading(builder, position + 1, weight * reading->weight);
        g_string_truncate(builder->code, before);
    }
}

static gboolean read_words(PinyinCorrector *self, const gchar *path, GHashTable *characters)
{
    FILE *file = g_fopen(path, "r");
    if (!file)
        return FALSE;
    gchar *line = NULL;
    size_t capacity = 0;
    WordBuilder builder = {.corrector = self, .code = g_string_sized_new(PINYIN_MAX_INPUT)};
    while (getline(&line, &capacity, file) >= 0) {
        gchar *tab = strchr(line, '\t');
        if (!tab)
            continue;
        *tab++ = '\0';
        gchar *end;
        guint64 frequency = g_ascii_strtoull(tab, &end, 10);
        if (end == tab || frequency < MIN_WORD_FREQUENCY ||
            !g_utf8_validate(line, -1, NULL))
            continue;
        glong chars = g_utf8_strlen(line, -1);
        if (chars < 2 || chars > MAX_WORD_CHARS)
            continue;
        builder.chars = chars;
        builder.combinations = 0;
        builder.frequency = frequency;
        guint index = 0;
        gboolean known = TRUE;
        for (const gchar *p = line; *p; p = g_utf8_next_char(p)) {
            GPtrArray *readings = g_hash_table_lookup(characters,
                GUINT_TO_POINTER(g_utf8_get_char(p)));
            if (!readings) {
                known = FALSE;
                break;
            }
            builder.readings[index++] = readings;
        }
        if (known)
            add_word_reading(&builder, 0, 1.0);
    }
    gboolean success = !ferror(file) && g_hash_table_size(self->words) > 0;
    g_string_free(builder.code, TRUE);
    free(line);
    fclose(file);
    return success;
}

static gboolean ensure_session(PinyinCorrector *self)
{
    if (self->session && self->api->find_session(self->session))
        return TRUE;
    self->session = self->api->create_session();
    if (!self->session)
        return FALSE;
    if (!self->api->select_schema(self->session, "luna_pinyin_simp")) {
        self->api->destroy_session(self->session);
        self->session = 0;
        return FALSE;
    }
    self->api->set_option(self->session, "ascii_mode", False);
    self->api->set_option(self->session, "zh_simp", True);
    return TRUE;
}

PinyinCorrector *pinyin_corrector_new(RimeApi *api, const gchar *shared_data)
{
    if (!api || !shared_data || !*shared_data)
        return NULL;
    PinyinCorrector *self = g_new0(PinyinCorrector, 1);
    self->api = api;
    self->syllables = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    self->words = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    GHashTable *characters = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                                  (GDestroyNotify)g_ptr_array_unref);
    g_autofree gchar *dictionary = g_build_filename(shared_data, "luna_pinyin.dict.yaml", NULL);
    g_autofree gchar *essay = g_build_filename(shared_data, "essay.txt", NULL);
    gboolean loaded = read_characters(self, dictionary, characters) &&
        read_words(self, essay, characters);
    g_hash_table_unref(characters);
    if (!loaded || !ensure_session(self)) {
        pinyin_corrector_free(self);
        return NULL;
    }
    return self;
}

static void add_match(PinyinCorrector *self, GHashTable *matches, const gchar *code, guint cost)
{
    WordEntry *entry = g_hash_table_lookup(self->words, code);
    if (!entry)
        return;
    Match *match = g_hash_table_lookup(matches, code);
    if (!match) {
        match = g_new0(Match, 1);
        match->pinyin = g_strdup(code);
        match->frequency = entry->frequency;
        match->cost = cost;
        g_hash_table_insert(matches, match->pinyin, match);
    } else {
        match->cost = MIN(match->cost, cost);
    }
}

static gint compare_matches(gconstpointer left, gconstpointer right)
{
    const Match *a = *(Match *const *)left;
    const Match *b = *(Match *const *)right;
    double a_score = (double)a->frequency / a->cost;
    double b_score = (double)b->frequency / b->cost;
    if (a_score != b_score)
        return a_score > b_score ? -1 : 1;
    if (a->cost != b->cost)
        return a->cost < b->cost ? -1 : 1;
    return strcmp(a->pinyin, b->pinyin);
}

static gchar *translate_full(PinyinCorrector *self, const gchar *code)
{
    RimeApi *api = self->api;
    api->clear_composition(self->session);
    for (const gchar *p = code; *p; p++) {
        if (!api->process_key(self->session, *p, 0)) {
            api->clear_composition(self->session);
            return NULL;
        }
    }
    gchar *result = NULL;
    RIME_STRUCT(RimeContext, context);
    if (api->get_context(self->session, &context)) {
        const gchar *preview = context.commit_text_preview;
        /* In librime 1.7.3 a preview appends any unconsumed input. A pure
         * Chinese preview equal to the first candidate therefore covers the
         * whole input. Read it without selecting or committing: 1.7.3 does
         * not implement _no_learning, and a shadow commit would learn. */
        if (preview && *preview && context.menu.num_candidates > 0 &&
            !g_strcmp0(preview, context.menu.candidates[0].text) &&
            g_utf8_validate(preview, -1, NULL)) {
            gboolean chinese = TRUE;
            for (const gchar *p = preview; *p; p = g_utf8_next_char(p)) {
                if (g_unichar_get_script(g_utf8_get_char(p)) != G_UNICODE_SCRIPT_HAN) {
                    chinese = FALSE;
                    break;
                }
            }
            if (chinese)
                result = g_strdup(preview);
        }
        api->free_context(&context);
    }
    api->clear_composition(self->session);
    return result;
}

GPtrArray *pinyin_corrector_query(PinyinCorrector *self, const gchar *input, guint limit)
{
    GPtrArray *result = g_ptr_array_new_with_free_func(correction_free);
    if (!self || !is_pinyin(input, PINYIN_MIN_INPUT, PINYIN_MAX_INPUT) ||
        g_hash_table_contains(self->syllables, input) ||
        g_hash_table_contains(self->words, input))
        return result;
    if (!ensure_session(self))
        return result;
    /* A normal first candidate can cover only a prefix (woainii -> 我爱你
     * with an i left over). Deduplicate only after a complete preview. */
    g_autofree gchar *normal_full = translate_full(self, input);
    limit = limit ? MIN(limit, MAX_RIME_QUERIES) : 2;
    GHashTable *matches = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, match_free);
    gsize length = strlen(input);
    gchar edit[PINYIN_MAX_INPUT + 2];
    /* One deletion, prioritizing an accidentally repeated letter. */
    for (gsize i = 0; i < length; i++) {
        memcpy(edit, input, i);
        strcpy(edit + i, input + i + 1);
        gboolean repeat = (i && input[i] == input[i - 1]) ||
            (i + 1 < length && input[i] == input[i + 1]);
        add_match(self, matches, edit, repeat ? 80 : 110);
    }
    /* One adjacent transposition. */
    for (gsize i = 0; i + 1 < length; i++) {
        if (input[i] == input[i + 1])
            continue;
        strcpy(edit, input);
        edit[i] = input[i + 1];
        edit[i + 1] = input[i];
        add_match(self, matches, edit, 90);
    }
    /* Same-row QWERTY neighbors. No arbitrary substitutions. */
    const gchar *rows[] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
    for (gsize i = 0; i < length; i++) {
        for (guint row = 0; row < G_N_ELEMENTS(rows); row++) {
            const gchar *position = strchr(rows[row], input[i]);
            if (!position)
                continue;
            strcpy(edit, input);
            if (position > rows[row]) {
                edit[i] = position[-1];
                add_match(self, matches, edit, 100);
            }
            if (position[1]) {
                edit[i] = position[1];
                add_match(self, matches, edit, 100);
            }
            break;
        }
    }
    /* One missing letter, anywhere in the word. */
    if (length < PINYIN_MAX_INPUT) {
        for (gsize i = 0; i <= length; i++) {
            memcpy(edit, input, i);
            strcpy(edit + i + 1, input + i);
            for (gchar letter = 'a'; letter <= 'z'; letter++) {
                edit[i] = letter;
                add_match(self, matches, edit, 120);
            }
        }
    }
    GPtrArray *ranked = g_ptr_array_new();
    GHashTableIter iterator;
    gpointer value;
    g_hash_table_iter_init(&iterator, matches);
    while (g_hash_table_iter_next(&iterator, NULL, &value))
        g_ptr_array_add(ranked, value);
    g_ptr_array_sort(ranked, compare_matches);
    for (guint i = 0; i < MIN(ranked->len, MAX_RIME_QUERIES) && result->len < limit; i++) {
        Match *match = g_ptr_array_index(ranked, i);
        g_autofree gchar *text = translate_full(self, match->pinyin);
        if (!text || !g_strcmp0(text, normal_full))
            continue;
        gboolean duplicate = FALSE;
        for (guint j = 0; j < result->len; j++) {
            PinyinCorrection *existing = g_ptr_array_index(result, j);
            if (!strcmp(existing->text, text)) {
                duplicate = TRUE;
                break;
            }
        }
        if (!duplicate) {
            PinyinCorrection *correction = g_new0(PinyinCorrection, 1);
            correction->text = g_steal_pointer(&text);
            correction->pinyin = g_strdup(match->pinyin);
            g_ptr_array_add(result, correction);
        }
    }
    g_ptr_array_unref(ranked);
    g_hash_table_unref(matches);
    return result;
}

void pinyin_corrector_free(PinyinCorrector *self)
{
    if (!self)
        return;
    if (self->session)
        self->api->destroy_session(self->session);
    g_hash_table_unref(self->syllables);
    g_hash_table_unref(self->words);
    g_free(self);
}
