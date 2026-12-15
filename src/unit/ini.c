/*
 * INI reader for unit files.
 *
 * Deliberately strict on structure, permissive on content: it rejects a line
 * that is neither a section header nor a key=value pair, because a silently
 * ignored line is how typos become "why is my service not starting".
 *
 * Operates on an explicit length, never on strlen: fuzz input and future
 * binary-safe sources may contain NUL bytes mid-buffer.
 */
#include "helmsman/compat.h"
#include "helmsman/str.h"
#include "helmsman/unit.h"

#include "core/alloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

static int push_entry(struct hs_ini *ini, struct hs_ini_entry *entry)
{
    struct hs_ini_entry *grown;
    size_t cap;

    if (ini->count == ini->cap) {
        cap = ini->cap ? ini->cap * 2 : 8;
        grown = hs_alloc(cap * sizeof(*grown));
        if (!grown)
            return -ENOMEM;
        if (ini->entries) {
            memcpy(grown, ini->entries, ini->count * sizeof(*grown));
            free(ini->entries);
        }
        ini->entries = grown;
        ini->cap = cap;
    }
    ini->entries[ini->count++] = *entry;
    return 0;
}

static int fail(struct hs_ini *ini, struct hs_ini_error *err, unsigned lineno,
                const char *message)
{
    if (err) {
        err->lineno = lineno;
        (void)snprintf(err->message, sizeof(err->message), "%s", message);
    }
    hs_ini_free(ini);
    return -EINVAL;
}

int hs_ini_parse(const char *text, size_t len, struct hs_ini *out,
                 struct hs_ini_error *err)
{
    char *section = NULL;
    size_t pos = 0;
    unsigned lineno = 0;
    unsigned section_lineno = 0;
    int rc = 0;

    if (!out || (!text && len > 0))
        return -EINVAL;

    memset(out, 0, sizeof(*out));
    if (err) {
        err->lineno = 0;
        err->message[0] = '\0';
    }

    section = hs_strdup("");
    if (!section)
        return -ENOMEM;

    while (pos < len) {
        size_t line_start = pos;
        size_t line_end = pos;
        size_t begin;
        size_t end;
        struct hs_ini_entry entry;

        while (line_end < len && text[line_end] != '\n')
            line_end++;
        pos = (line_end < len) ? line_end + 1 : len;
        lineno++;

        if (line_end > line_start && text[line_end - 1] == '\r')
            line_end--;

        begin = line_start;
        while (begin < line_end && is_space(text[begin]))
            begin++;
        end = line_end;
        while (end > begin && is_space(text[end - 1]))
            end--;
        if (begin == end)
            continue;
        for (size_t q = begin; q < end; q++) {
            if (text[q] == '\0') {
                free(section);
                return fail(out, err, lineno,
                            "NUL byte inside the unit file");
            }
        }
        if (text[begin] == '#' || text[begin] == ';')
            continue;

        if (text[begin] == '[') {
            size_t close = begin + 1;
            size_t tail;
            char *name;

            while (close < end && text[close] != ']')
                close++;
            if (close == end) {
                free(section);
                return fail(out, err, lineno, "section header is missing ']'");
            }
            tail = close + 1;
            while (tail < end && is_space(text[tail]))
                tail++;
            if (tail != end) {
                free(section);
                return fail(out, err, lineno,
                            "trailing characters after section header");
            }
            if (close == begin + 1) {
                free(section);
                return fail(out, err, lineno, "empty section name");
            }
            name = hs_strndup(text + begin + 1, close - begin - 1);
            if (!name) {
                free(section);
                hs_ini_free(out);
                return -ENOMEM;
            }
            free(section);
            section = name;
            section_lineno = lineno;
            continue;
        }

        {
            size_t eq = begin;
            size_t key_end;
            size_t value_begin;
            size_t i;

            while (eq < end && text[eq] != '=')
                eq++;
            if (eq == end) {
                free(section);
                return fail(out, err, lineno,
                            "expected a section header or key=value");
            }
            key_end = eq;
            while (key_end > begin && is_space(text[key_end - 1]))
                key_end--;
            if (key_end == begin) {
                free(section);
                return fail(out, err, lineno, "empty key before '='");
            }
            for (i = begin; i < key_end; i++) {
                if (is_space(text[i]) || text[i] == '[' || text[i] == ']') {
                    free(section);
                    return fail(out, err, lineno,
                                "key must not contain whitespace or brackets");
                }
            }

            value_begin = eq + 1;
            while (value_begin < end && is_space(text[value_begin]))
                value_begin++;

            entry.section = hs_strdup(section);
            entry.key = hs_strndup(text + begin, key_end - begin);
            entry.value = hs_strndup(text + value_begin, end - value_begin);
            entry.lineno = lineno;
            entry.section_lineno = section_lineno;
            if (!entry.section || !entry.key || !entry.value) {
                free(entry.section);
                free(entry.key);
                free(entry.value);
                free(section);
                hs_ini_free(out);
                return -ENOMEM;
            }
            rc = push_entry(out, &entry);
            if (rc != 0) {
                free(entry.section);
                free(entry.key);
                free(entry.value);
                free(section);
                hs_ini_free(out);
                return rc;
            }
        }
    }

    free(section);
    return 0;
}

void hs_ini_free(struct hs_ini *ini)
{
    size_t i;

    if (!ini)
        return;
    for (i = 0; i < ini->count; i++) {
        free(ini->entries[i].section);
        free(ini->entries[i].key);
        free(ini->entries[i].value);
    }
    free(ini->entries);
    ini->entries = NULL;
    ini->count = 0;
    ini->cap = 0;
}
