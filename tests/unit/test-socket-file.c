/*
 * The file an AF_UNIX address names, handled by identity.
 *
 * The rules under test are the ones that keep a manager from deleting what it
 * did not create: a regular file where a socket should go is a collision, a
 * socket of our own left by a previous run is a leftover, and removal afterwards
 * only touches the inode this run bound. The last one is the reason the
 * functions carry (dev, ino) instead of a path alone.
 */
#include "supervisor-internal.h"

#include "framework/hs_test.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int make_dir(char *buf, size_t cap)
{
    (void)snprintf(buf, cap, "/tmp/hs-sockfile.XXXXXX");
    return mkdtemp(buf) ? 0 : -errno;
}

static int place_socket(const char *path)
{
    struct sockaddr_un sa;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int rc;

    if (fd < 0)
        return -errno;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    (void)snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    rc = bind(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc != 0)
        rc = -errno;
    (void)close(fd);
    return rc;
}

/* A name that is taken by something this manager could not have made is left
 * alone and reported, whatever the something is. */
static void foreign_nodes_are_kept(void)
{
    char dir[64];
    char path[128];
    FILE *f;

    HS_REQUIRE(make_dir(dir, sizeof(dir)) == 0);
    (void)snprintf(path, sizeof(path), "%s/plain", dir);
    f = fopen(path, "w");
    HS_REQUIRE(f != NULL);
    (void)fclose(f);
    HS_EQ_I64(hs_socket_file_clear(path), -EEXIST);
    HS_REQUIRE(access(path, F_OK) == 0);

    /* A directory is not a socket either, and a directory is the one node the
     * wrong removal would hurt most: its contents go with it. */
    (void)snprintf(path, sizeof(path), "%s/sub", dir);
    HS_REQUIRE(mkdir(path, 0755) == 0);
    HS_EQ_I64(hs_socket_file_clear(path), -EEXIST);
    HS_REQUIRE(access(path, F_OK) == 0);

    (void)unlink(path);
    {
        char file[128];

        (void)snprintf(file, sizeof(file), "%s/plain", dir);
        (void)unlink(file);
        (void)rmdir(path);
    }
    (void)rmdir(dir);
}

/* A socket of ours left by a previous run is a leftover: clearing the name is
 * the whole point of taking the address over. */
static void our_leftover_socket_is_cleared(void)
{
    char dir[64];
    char path[128];

    HS_REQUIRE(make_dir(dir, sizeof(dir)) == 0);
    (void)snprintf(path, sizeof(path), "%s/listen", dir);
    HS_REQUIRE(place_socket(path) == 0);
    HS_REQUIRE(access(path, F_OK) == 0);
    HS_EQ_I64(hs_socket_file_clear(path), 0);
    HS_REQUIRE(access(path, F_OK) != 0);
    (void)rmdir(dir);
}

/* Nothing there is nothing to clear, and a parent that does not exist is left
 * for bind() to report with the address in the message. */
static void absent_names_are_free(void)
{
    char dir[64];
    char path[128];
    char deep[160];

    HS_REQUIRE(make_dir(dir, sizeof(dir)) == 0);
    (void)snprintf(path, sizeof(path), "%s/never", dir);
    HS_EQ_I64(hs_socket_file_clear(path), 0);
    (void)snprintf(deep, sizeof(deep), "%s/no/such/dir/listen", dir);
    HS_EQ_I64(hs_socket_file_clear(deep), 0);
    (void)rmdir(dir);
}

/* What bind() created is what the name refers to, and only that inode may be
 * removed later. */
static void identity_round_trip(void)
{
    char dir[64];
    char path[128];
    dev_t dev = 0;
    ino_t ino = 0;
    struct stat st;

    HS_REQUIRE(make_dir(dir, sizeof(dir)) == 0);
    (void)snprintf(path, sizeof(path), "%s/listen", dir);
    HS_REQUIRE(place_socket(path) == 0);
    HS_EQ_I64(hs_socket_file_identify(path, &dev, &ino), 0);
    HS_REQUIRE(dev != 0 || ino != 0);
    HS_REQUIRE(stat(path, &st) == 0);
    HS_EQ_U64((uint64_t)st.st_ino, (uint64_t)ino);
    HS_EQ_U64((uint64_t)st.st_dev, (uint64_t)dev);

    /* A wrong identity removes nothing: a name reused by another run is not
     * this run's file. */
    hs_socket_file_remove(path, dev, ino + 1);
    HS_REQUIRE(access(path, F_OK) == 0);
    hs_socket_file_remove(path, dev, ino);
    HS_REQUIRE(access(path, F_OK) != 0);
    (void)rmdir(dir);
}

/* A regular file that appeared after the bind is not the socket: the identity
 * check keeps the removal away from it too. */
static void same_name_other_file_survives(void)
{
    char dir[64];
    char path[128];
    dev_t dev = 0;
    ino_t ino = 0;
    FILE *f;

    HS_REQUIRE(make_dir(dir, sizeof(dir)) == 0);
    (void)snprintf(path, sizeof(path), "%s/listen", dir);
    HS_REQUIRE(place_socket(path) == 0);
    HS_EQ_I64(hs_socket_file_identify(path, &dev, &ino), 0);
    HS_REQUIRE(unlink(path) == 0);
    f = fopen(path, "w");
    HS_REQUIRE(f != NULL);
    (void)fclose(f);
    hs_socket_file_remove(path, dev, ino);
    HS_REQUIRE(access(path, F_OK) == 0);
    (void)unlink(path);
    (void)rmdir(dir);
}

/* What is not a socket cannot be identified as one. */
static void identify_rejects_other_nodes(void)
{
    char dir[64];
    char path[128];
    dev_t dev = 0;
    ino_t ino = 0;
    FILE *f;

    HS_REQUIRE(make_dir(dir, sizeof(dir)) == 0);
    (void)snprintf(path, sizeof(path), "%s/plain", dir);
    f = fopen(path, "w");
    HS_REQUIRE(f != NULL);
    (void)fclose(f);
    HS_EQ_I64(hs_socket_file_identify(path, &dev, &ino), -ENOTSOCK);
    (void)unlink(path);
    HS_EQ_I64(hs_socket_file_identify(path, &dev, &ino), -ENOENT);
    (void)rmdir(dir);
}

int main(int argc, char **argv)
{
    const struct hs_test_case cases[] = {
        { "foreign nodes are kept", foreign_nodes_are_kept },
        { "our leftover socket is cleared", our_leftover_socket_is_cleared },
        { "absent names are free", absent_names_are_free },
        { "identity round trip", identity_round_trip },
        { "a replacement under the same name survives",
          same_name_other_file_survives },
        { "identify rejects other nodes", identify_rejects_other_nodes },
    };

    return hs_test_run(cases, HS_ARRAY_LEN(cases), argc, argv);
}
