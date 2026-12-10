/*
 * helmsman-check: validate unit files without starting anything.
 *
 * Exit 0 when every file loads, 1 when any diagnostic is an error, 2 on a
 * usage or I/O problem. The same loader runs in PID 1, so a unit that passes
 * here is accepted there.
 */
#include "helmsman/compat.h"
#include "helmsman/unit.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_UNIT_BYTES (1024 * 1024)

static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    size_t n;

    if (!f)
        return NULL;
    buf = malloc(MAX_UNIT_BYTES + 1);
    if (!buf) {
        (void)fclose(f);
        errno = ENOMEM;
        return NULL;
    }
    n = fread(buf, 1, MAX_UNIT_BYTES + 1, f);
    if (ferror(f)) {
        (void)fclose(f);
        free(buf);
        errno = EIO;
        return NULL;
    }
    (void)fclose(f);
    if (n > MAX_UNIT_BYTES) {
        free(buf);
        errno = EFBIG;
        return NULL;
    }
    buf[n] = '\0';
    *len = n;
    return buf;
}

static void print_fields(void)
{
    size_t i;

    for (i = 0; i < hs_service_field_count; i++) {
        const struct hs_field *f = &hs_service_fields[i];
        const struct hs_field_choice *c;

        printf("[%s] %s = ", f->section, f->name);
        switch (f->kind) {
        case HS_FIELD_STRING:
            printf("<string>");
            break;
        case HS_FIELD_BOOL:
            printf("yes|no");
            break;
        case HS_FIELD_INT:
            printf("<integer>");
            break;
        case HS_FIELD_DURATION:
            printf("<duration>");
            break;
        case HS_FIELD_ENUM:
            for (c = f->choices; c && c->name; c++)
                printf("%s%s", c->name, c[1].name ? "|" : "");
            break;
        case HS_FIELD_STRVEC:
            printf("<string, may repeat>");
            break;
        }
        printf("\n    %s\n", f->help);
    }
}

static int check_one(const char *path)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    char name[128];
    char *text;
    size_t len = 0;
    size_t i;
    int rc;

    text = read_file(path, &len);
    if (!text) {
        fprintf(stderr, "%s: cannot read: %s\n", path, strerror(errno));
        return 2;
    }
    hs_service_config_init(&cfg);
    rc = hs_unit_load(text, len, &cfg, &diags);
    free(text);

    if (rc == -ENOMEM) {
        fprintf(stderr, "%s: out of memory\n", path);
        hs_service_config_free(&cfg);
        return 2;
    }
    hs_unit_name_from_path(path, name, sizeof(name));
    for (i = 0; i < diags.count; i++) {
        const struct hs_diag *d = &diags.items[i];

        printf("%s:%u: %s: %s", name, d->lineno,
               d->severity == HS_DIAG_ERROR ? "error" : "warning",
               d->message);
        if (d->hint[0] != '\0')
            printf(" (%s)", d->hint);
        printf("\n");
    }
    if (rc == 0 && diags.count == 0)
        printf("%s: ok\n", name);
    hs_service_config_free(&cfg);
    return rc == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int status = 0;
    int i;

    if (argc < 2 || strcmp(argv[1], "--help") == 0 ||
        strcmp(argv[1], "-h") == 0) {
        fprintf(stderr,
                "usage: helmsman-check [--fields] FILE.service...\n"
                "  --fields  list every key the loader understands\n");
        return argc < 2 ? 2 : 0;
    }
    if (strcmp(argv[1], "--fields") == 0) {
        print_fields();
        return 0;
    }
    for (i = 1; i < argc; i++) {
        int rc = check_one(argv[i]);

        if (rc > status)
            status = rc;
    }
    return status;
}
