/*
 * The names a section may have, and what a wrong one is told.
 *
 * One list drives three answers: which sections are accepted, which bit a
 * section sets in a unit's claims, and what a typo is suggested. They are
 * together here because two of them drifting apart is a defect this code has
 * already had once (a section accepted but never suggested, or the reverse).
 */
#include "helmsman/unit.h"

#include "helmsman/compat.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/*
 * The one list of sections. Both the accepted-name check and the typo
 * suggestion walk it, so a section added here cannot be missing from the
 * suggestions -- the two lists drifting apart is a defect this file has
 * already had once.
 */
static const char *const known_sections[] = { "Unit",  "Service", "Socket",
                                              "Timer", "Mount", "Install" };

/*
 * "[service]" is not a section, and the consequence (every key under it is
 * ignored, then "ExecStart is required" fires somewhere else) is far from the
 * cause. Match case-insensitively and say which section was meant.
 */
const char *hs_unit_suggest_section(const char *section)
{
    size_t i;
    size_t j;

    for (i = 0; i < HS_ARRAY_LEN(known_sections); i++) {
        if (strlen(known_sections[i]) != strlen(section))
            continue;
        for (j = 0; section[j]; j++) {
            char a = section[j];
            char b = known_sections[i][j];

            if (a >= 'a' && a <= 'z')
                a = (char)(a - 'a' + 'A');
            if (b >= 'a' && b <= 'z')
                b = (char)(b - 'a' + 'A');
            if (a != b)
                break;
        }
        if (!section[j]) {
            static char hint[64];

            (void)snprintf(hint, sizeof(hint),
                           "did you mean [%s]? keys there would be ignored",
                           known_sections[i]);
            return hint;
        }
    }
    return NULL;
}

/* The section a unit claims to be. Kept as bits because the kind rules ask
 * "which claims does this file make", and a mount unit has to refuse a
 * [Service] it would otherwise never look at. */
unsigned hs_unit_section_bit(const char *section)
{
    if (strcmp(section, "Unit") == 0)
        return HS_SECTION_UNIT;
    if (strcmp(section, "Service") == 0)
        return HS_SECTION_SERVICE;
    if (strcmp(section, "Socket") == 0)
        return HS_SECTION_SOCKET;
    if (strcmp(section, "Timer") == 0)
        return HS_SECTION_TIMER;
    if (strcmp(section, "Mount") == 0)
        return HS_SECTION_MOUNT;
    if (strcmp(section, "Install") == 0)
        return HS_SECTION_INSTALL;
    return 0;
}

bool hs_unit_section_known(const char *section)
{
    size_t i;

    for (i = 0; i < HS_ARRAY_LEN(known_sections); i++)
        if (strcmp(section, known_sections[i]) == 0)
            return true;
    return false;
}

/*
 * [X-...] is the declared place for annotations this manager does not read: a
 * unit carrying its own metadata must not fail to load because of it. The
 * prefix is the whole point -- it makes "I do not know this" and "you spelt it
 * wrong" different answers instead of one.
 */
bool hs_unit_section_extension(const char *section)
{
    return section[0] == 'X' && section[1] == '-';
}

