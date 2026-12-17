/*
 * Accept= and the template spelling.
 *
 * A template unit is not a service: "foo@.service" names a factory, and
 * "foo@3.service" names one product. The factory has no ExecStart= of its own
 * to run at boot, so the loader has to recognise it, and the socket that
 * accepts connections has to be told to point at one.
 */
#include "helmsman/install.h"
#include "helmsman/unit.h"

#include "framework/hs_test.h"
#include "helmsman/supervise.h"

static void load_kind(const char *text, enum hs_unit_kind kind,
                      struct hs_service_config *cfg, struct hs_diag_list *diags)
{
    int rc;

    hs_diag_init(diags);
    hs_service_config_init(cfg);
    rc = hs_unit_load_kind(text, strlen(text), cfg, kind, diags);
    HS_CHECK(rc == 0);
}

static void test_template_names(void)
{
    char buf[HS_UNIT_NAME_MAX];

    HS_CHECK(hs_unit_name_is_template("foo@.service"));
    /* Templates are a service concept here: "a@.socket" is just a name. */
    HS_CHECK(!hs_unit_name_is_template("a@.socket"));
    HS_CHECK(!hs_unit_name_is_template("foo.service"));
    HS_CHECK(!hs_unit_name_is_template("foo@.service.service"));
    /* With a name between "@" and "." it is an instance, not a template. */
    HS_CHECK(!hs_unit_name_is_template("foo@1.service"));
    HS_CHECK(!hs_unit_name_is_template("foo@bar.service"));
    HS_CHECK(!hs_unit_name_is_template("foo@bar.baz.service"));
    HS_CHECK(!hs_unit_name_is_template(NULL));

    HS_CHECK(hs_unit_template_of_instance("foo@3.service", buf, sizeof(buf)));
    HS_EQ_STR(buf, "foo@.service");
    HS_CHECK(!hs_unit_template_of_instance("foo.service", buf, sizeof(buf)));
    HS_CHECK(!hs_unit_template_of_instance("foo@.service", buf, sizeof(buf)));

    HS_CHECK(hs_unit_instance_name("foo@.service", 7, buf, sizeof(buf)));
    HS_EQ_STR(buf, "foo@7.service");
    HS_CHECK(!hs_unit_instance_name("foo.service", 7, buf, sizeof(buf)));
    HS_CHECK(!hs_unit_instance_name("foo@.service", 7, buf, 8));
}

static void test_defaults(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    load_kind("[Socket]\nListenStream=/run/a.sock\n", HS_UNIT_SOCKET, &cfg,
              &diags);
    HS_CHECK(!cfg.accept_connections);
    /* 24, not systemd's 64: the unit table holds 32 and eight slots are never
     * given to a connection. A default the array cannot hold is a limit that
     * is promised in the docs and never reached on the machine. */
    HS_EQ_U64(cfg.max_connections, HS_SUPERVISOR_MAX_INSTANCES);
    hs_service_config_free(&cfg);

    /* A number the table cannot hold is a warning at load, not a surprise at
     * the first connection: 24 instances fit and the rest are refused by the
     * array, so the unit file should hear about it before then. */
    load_kind("[Socket]\nListenStream=/run/a.sock\nMaxConnections=100\n",
              HS_UNIT_SOCKET, &cfg, &diags);
    HS_EQ_U64(cfg.max_connections, 100);
    HS_CHECK(diags.warnings >= 1);
    hs_service_config_free(&cfg);

    load_kind("[Socket]\nListenStream=/run/a.sock\nMaxConnections=8\n",
              HS_UNIT_SOCKET, &cfg, &diags);
    HS_EQ_U64(cfg.max_connections, 8);
    HS_EQ_U64(diags.warnings, 0);
    hs_service_config_free(&cfg);
}

static void test_accept_fields(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    load_kind("[Socket]\nListenStream=/run/a.sock\nAccept=yes\n"
              "MaxConnections=7\n", HS_UNIT_SOCKET, &cfg, &diags);
    HS_CHECK(cfg.accept_connections);
    HS_EQ_U64(cfg.max_connections, 7);

    hs_service_config_free(&cfg);
    /* 0 means "no limit", not "refuse everything". */
    load_kind("[Socket]\nListenStream=/run/a.sock\nAccept=yes\n"
              "MaxConnections=0\n", HS_UNIT_SOCKET, &cfg, &diags);
    HS_EQ_U64(cfg.max_connections, 0);
    hs_service_config_free(&cfg);
}

static void test_accept_rejects_a_datagram(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    int rc;

    hs_diag_init(&diags);
    hs_service_config_init(&cfg);
    static const char text[] = "[Socket]\nListenDatagram=/run/a.sock\n"
                               "Accept=yes\n";
    rc = hs_unit_load_kind(text, strlen(text), &cfg, HS_UNIT_SOCKET, &diags);
    HS_CHECK(rc == 0); /* errors live in the diagnostics */
    HS_CHECK(diags.errors > 0);
    hs_service_config_free(&cfg);
}

static void test_accept_rejects_a_plain_service(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;
    int rc;

    hs_diag_init(&diags);
    hs_service_config_init(&cfg);
    static const char text[] = "[Socket]\nListenStream=/run/a.sock\n"
                               "Accept=yes\nService=echo.service\n";
    rc = hs_unit_load_kind(text, strlen(text), &cfg, HS_UNIT_SOCKET, &diags);
    HS_CHECK(rc == 0); /* errors live in the diagnostics */
    HS_CHECK(diags.errors > 0);
    hs_service_config_free(&cfg);
}

static void test_accept_takes_a_template_service(void)
{
    struct hs_service_config cfg;
    struct hs_diag_list diags;

    load_kind("[Socket]\nListenStream=/run/a.sock\nAccept=yes\n"
              "Service=echo@.service\n", HS_UNIT_SOCKET, &cfg, &diags);
    HS_EQ_STR(cfg.service, "echo@.service");
    hs_service_config_free(&cfg);
}

static const struct hs_test_case cases[] = {
    {"template-names", test_template_names},
    {"defaults", test_defaults},
    {"accept-fields", test_accept_fields},
    {"accept-datagram", test_accept_rejects_a_datagram},
    {"accept-plain-service", test_accept_rejects_a_plain_service},
    {"accept-template-service", test_accept_takes_a_template_service},
};

int main(int argc, char **argv)
{
    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
