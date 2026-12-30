#include "parked_ledger.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures = 0;
static int checks = 0;

static double abs_d(double value)
{
    return value < 0.0 ? -value : value;
}

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define CHECK_NEAR(actual, expected)                                           \
    do {                                                                       \
        double a_ = (actual);                                                  \
        double e_ = (expected);                                                \
        checks++;                                                              \
        if (abs_d(a_ - e_) > 1e-6) {                                           \
            fprintf(stderr, "FAIL %s:%d: %s = %.6f, expected %.6f\n",          \
                    __FILE__, __LINE__, #actual, a_, e_);                      \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static ParkedEntry make_entry(uint32_t wid, pid_t pid, const char *app_id)
{
    ParkedEntry e;
    memset(&e, 0, sizeof(e));
    e.window_id = wid;
    e.pid = pid;
    e.proc_start_sec = 1700000000ULL;
    e.proc_start_usec = 123456ULL;
    e.x = 100.0;
    e.y = 200.0;
    e.width = 800.0;
    e.height = 600.0;
    snprintf(e.app_id, sizeof(e.app_id), "%s", app_id);
    return e;
}

static ParkRect rect(double x, double y, double width, double height)
{
    ParkRect r = {x, y, width, height};
    return r;
}

static void test_upsert_dedup_remove_capacity(void)
{
    ParkedLedger ledger;
    parked_ledger_init(&ledger);
    CHECK(ledger.count == 0);
    CHECK(parked_ledger_find(&ledger, 1) == NULL);
    CHECK(!parked_ledger_remove(&ledger, 1));

    ParkedEntry e1 = make_entry(1, 111, "com.example.App");
    CHECK(parked_ledger_upsert(&ledger, &e1));
    CHECK(ledger.count == 1);
    ParkedEntry *found = parked_ledger_find(&ledger, 1);
    CHECK(found != NULL);
    if (found != NULL) {
        CHECK(found->pid == 111);
        CHECK_NEAR(found->x, 100.0);
    }

    ParkedEntry e1b = make_entry(1, 222, "com.example.Other");
    e1b.x = 321.0;
    CHECK(parked_ledger_upsert(&ledger, &e1b));
    CHECK(ledger.count == 1);
    found = parked_ledger_find(&ledger, 1);
    CHECK(found != NULL);
    if (found != NULL) {
        CHECK(found->pid == 222);
        CHECK(strcmp(found->app_id, "com.example.Other") == 0);
        CHECK_NEAR(found->x, 321.0);
    }

    ParkedEntry e2 = make_entry(2, 333, "com.example.Two");
    CHECK(parked_ledger_upsert(&ledger, &e2));
    CHECK(ledger.count == 2);
    CHECK(parked_ledger_remove(&ledger, 1));
    CHECK(ledger.count == 1);
    CHECK(parked_ledger_find(&ledger, 1) == NULL);
    CHECK(parked_ledger_find(&ledger, 2) != NULL);
    CHECK(!parked_ledger_remove(&ledger, 1));

    ParkedEntry invalid = make_entry(0, 111, "com.example.Bad");
    CHECK(!parked_ledger_upsert(&ledger, &invalid));
    invalid = make_entry(7, 0, "com.example.Bad");
    CHECK(!parked_ledger_upsert(&ledger, &invalid));
    invalid = make_entry(7, 111, "com.example.Bad");
    invalid.width = -10.0;
    CHECK(!parked_ledger_upsert(&ledger, &invalid));
    invalid.width = 10.0;
    invalid.x = __builtin_nan("");
    CHECK(!parked_ledger_upsert(&ledger, &invalid));

    ParkedLedger full;
    parked_ledger_init(&full);
    for (size_t i = 0; i < PARKED_LEDGER_MAX; i++) {
        ParkedEntry e = make_entry((uint32_t)(i + 1), (pid_t)(1000 + i),
                                   "com.example.Fill");
        CHECK(parked_ledger_upsert(&full, &e));
    }
    CHECK(full.count == PARKED_LEDGER_MAX);
    ParkedEntry overflow = make_entry(PARKED_LEDGER_MAX + 1, 9999,
                                      "com.example.Overflow");
    CHECK(!parked_ledger_upsert(&full, &overflow));
    CHECK(full.count == PARKED_LEDGER_MAX);
    ParkedEntry existing = make_entry(1, 7777, "com.example.Update");
    CHECK(parked_ledger_upsert(&full, &existing));
    CHECK(full.count == PARKED_LEDGER_MAX);
    found = parked_ledger_find(&full, 1);
    CHECK(found != NULL);
    if (found != NULL) {
        CHECK(found->pid == 7777);
    }
}

static void test_roundtrip_and_sanitize(void)
{
    ParkedLedger ledger;
    parked_ledger_init(&ledger);
    ParkedEntry e1 = make_entry(10, 1234, "com.foo\t bar\nbaz");
    e1.proc_start_sec = 1712345678ULL;
    e1.proc_start_usec = 654321ULL;
    e1.x = -42.5;
    e1.y = 17.25;
    e1.width = 1024.0;
    e1.height = 768.5;
    CHECK(parked_ledger_upsert(&ledger, &e1));
    ParkedEntry *stored = parked_ledger_find(&ledger, 10);
    CHECK(stored != NULL);
    if (stored != NULL) {
        CHECK(strcmp(stored->app_id, "com.foo__bar_baz") == 0);
        for (const char *p = stored->app_id; *p != '\0'; p++) {
            CHECK((unsigned char)*p > 0x20 && (unsigned char)*p != 0x7f);
        }
    }

    ParkedEntry e2 = make_entry(11, 4321, "");
    CHECK(parked_ledger_upsert(&ledger, &e2));

    char buf[4096];
    size_t len = 0;
    CHECK(parked_ledger_serialize(&ledger, buf, sizeof(buf), &len));
    CHECK(len > 0);
    CHECK(strncmp(buf, "version 1\n", 10) == 0);
    CHECK(strchr(buf, '\t') == NULL);

    ParkedLedger parsed;
    CHECK(parked_ledger_parse(&parsed, buf, len));
    CHECK(parsed.count == 2);
    const ParkedEntry *p1 = parked_ledger_find_const(&parsed, 10);
    CHECK(p1 != NULL);
    if (p1 != NULL) {
        CHECK(p1->window_id == 10);
        CHECK(p1->pid == 1234);
        CHECK(p1->proc_start_sec == 1712345678ULL);
        CHECK(p1->proc_start_usec == 654321ULL);
        CHECK(strcmp(p1->app_id, "com.foo__bar_baz") == 0);
        CHECK_NEAR(p1->x, -42.5);
        CHECK_NEAR(p1->y, 17.25);
        CHECK_NEAR(p1->width, 1024.0);
        CHECK_NEAR(p1->height, 768.5);
    }
    const ParkedEntry *p2 = parked_ledger_find_const(&parsed, 11);
    CHECK(p2 != NULL);
    if (p2 != NULL) {
        CHECK(p2->app_id[0] == '\0');
    }

    char buf2[4096];
    size_t len2 = 0;
    CHECK(parked_ledger_serialize(&parsed, buf2, sizeof(buf2), &len2));
    CHECK(len2 == len);
    CHECK(memcmp(buf, buf2, len) == 0);

    char tiny[8];
    CHECK(!parked_ledger_serialize(&ledger, tiny, sizeof(tiny), NULL));
}

static void test_parse_malformed(void)
{
    const char *text =
        "version 1\r\n"
        "garbage line\n"
        "entry 1 2 3 4 5 6 7 8\n"
        "entry 10 123 1 2 100 100 -5 600 com.bad.neg\n"
        "entry 11 123 1 2 100 100 800 0 com.bad.zero\n"
        "entry 12 123 1 2 nan 100 800 600 com.bad.nan\n"
        "entry 13 123 1 2 100 100 inf 600 com.bad.inf\n"
        "entry 14 123 999999999999999999999999 2 100 100 800 600 com.bad.overflow\n"
        "entry 15 123 1 1000000 100 100 800 600 com.bad.usec\n"
        "entry 16 0 1 2 100 100 800 600 com.bad.pid\n"
        "entry 17 123 1 2 100 100 800 600 com.bad.extra tokens\n"
        "entry 42 555 123456 654321 10.5 -20.25 640 480 com.test.app\r\n";
    ParkedLedger ledger;
    CHECK(parked_ledger_parse(&ledger, text, strlen(text)));
    CHECK(ledger.count == 1);
    const ParkedEntry *e = parked_ledger_find_const(&ledger, 42);
    CHECK(e != NULL);
    if (e != NULL) {
        CHECK(e->pid == 555);
        CHECK(e->proc_start_sec == 123456ULL);
        CHECK(e->proc_start_usec == 654321ULL);
        CHECK_NEAR(e->x, 10.5);
        CHECK_NEAR(e->y, -20.25);
        CHECK_NEAR(e->width, 640.0);
        CHECK_NEAR(e->height, 480.0);
        CHECK(strcmp(e->app_id, "com.test.app") == 0);
    }

    CHECK(parked_ledger_parse(&ledger, "", 0));
    CHECK(ledger.count == 0);
    CHECK(parked_ledger_parse(&ledger, NULL, 0));
    CHECK(ledger.count == 0);
    const char *header_only = "version 1\n";
    CHECK(parked_ledger_parse(&ledger, header_only, strlen(header_only)));
    CHECK(ledger.count == 0);
    const char *bad_header = "version 2\n";
    CHECK(!parked_ledger_parse(&ledger, bad_header, strlen(bad_header)));
    CHECK(ledger.count == 0);
}

static void test_clamp_restore_point(void)
{
    ParkRect main_display = rect(0.0, 0.0, 1440.0, 900.0);
    ParkRect right_display = rect(1440.0, 0.0, 1920.0, 1080.0);
    ParkRect displays[] = {main_display, right_display};
    double rx = 0.0;
    double ry = 0.0;

    CHECK(parked_clamp_restore_point(
        rect(100.0, 100.0, 800.0, 600.0), rect(0.0, 0.0, 800.0, 600.0),
        displays, 2, main_display, &rx, &ry));
    CHECK_NEAR(rx, 100.0);
    CHECK_NEAR(ry, 100.0);

    CHECK(parked_clamp_restore_point(
        rect(2000.0, 100.0, 800.0, 600.0), rect(0.0, 0.0, 800.0, 600.0),
        displays, 2, main_display, &rx, &ry));
    CHECK_NEAR(rx, 2000.0);
    CHECK_NEAR(ry, 100.0);

    CHECK(parked_clamp_restore_point(
        rect(2500.0, 200.0, 800.0, 600.0), rect(0.0, 0.0, 800.0, 600.0),
        &main_display, 1, main_display, &rx, &ry));
    CHECK_NEAR(rx, 640.0);
    CHECK_NEAR(ry, 200.0);

    ParkRect offset_fallback = rect(100.0, 50.0, 1200.0, 800.0);
    CHECK(parked_clamp_restore_point(
        rect(5000.0, 5000.0, 800.0, 600.0), rect(0.0, 0.0, 800.0, 600.0),
        &main_display, 1, offset_fallback, &rx, &ry));
    CHECK_NEAR(rx, 500.0);
    CHECK_NEAR(ry, 250.0);

    CHECK(parked_clamp_restore_point(
        rect(-2000.0, -1000.0, 800.0, 600.0), rect(0.0, 0.0, 800.0, 600.0),
        &main_display, 1, main_display, &rx, &ry));
    CHECK_NEAR(rx, 0.0);
    CHECK_NEAR(ry, 0.0);

    CHECK(parked_clamp_restore_point(
        rect(5000.0, 5000.0, 2000.0, 1500.0),
        rect(0.0, 0.0, 2000.0, 1500.0), &main_display, 1, main_display,
        &rx, &ry));
    CHECK_NEAR(rx, 0.0);
    CHECK_NEAR(ry, 0.0);

    CHECK(parked_clamp_restore_point(
        rect(3000.0, 100.0, 0.0, 0.0), rect(0.0, 0.0, 800.0, 600.0),
        &main_display, 1, main_display, &rx, &ry));
    CHECK_NEAR(rx, 640.0);
    CHECK_NEAR(ry, 100.0);

    CHECK(parked_clamp_restore_point(
        rect(__builtin_nan(""), __builtin_nan(""), 800.0, 600.0),
        rect(0.0, 0.0, 800.0, 600.0), &main_display, 1, main_display,
        &rx, &ry));
    CHECK_NEAR(rx, 0.0);
    CHECK_NEAR(ry, 0.0);

    CHECK(!parked_clamp_restore_point(
        rect(100.0, 100.0, 800.0, 600.0), rect(0.0, 0.0, 800.0, 600.0),
        &main_display, 1, main_display, NULL, &ry));
    CHECK(!parked_clamp_restore_point(
        rect(100.0, 100.0, 800.0, 600.0), rect(0.0, 0.0, 800.0, 600.0),
        &main_display, 1, main_display, &rx, NULL));
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        if (dir != NULL) {
            struct dirent *entry = NULL;
            while ((entry = readdir(dir)) != NULL) {
                if (strcmp(entry->d_name, ".") == 0 ||
                    strcmp(entry->d_name, "..") == 0) {
                    continue;
                }
                char child[PATH_MAX];
                int n = snprintf(child, sizeof(child), "%s/%s", path,
                                 entry->d_name);
                if (n > 0 && (size_t)n < sizeof(child)) {
                    remove_tree(child);
                }
            }
            closedir(dir);
        }
        (void)rmdir(path);
    } else {
        (void)unlink(path);
    }
}

static void test_save_load_atomic(void)
{
    char tmpl[] = "/tmp/bspm-ledger-test.XXXXXX";
    char *root = mkdtemp(tmpl);
    CHECK(root != NULL);
    if (root == NULL) {
        return;
    }

    const char *old_home = getenv("HOME");
    char *old_home_copy = old_home != NULL ? strdup(old_home) : NULL;
    CHECK(setenv("HOME", root, 1) == 0);

    char parked_path[PATH_MAX];
    int n = snprintf(parked_path, sizeof(parked_path),
                     "%s/Library/Application Support/bspm/bspm.parked", root);
    CHECK(n > 0 && (size_t)n < sizeof(parked_path));

    ParkedLedger empty;
    parked_ledger_init(&empty);
    ParkedLedger loaded;
    parked_ledger_init(&loaded);
    CHECK(parked_ledger_load(&loaded));
    CHECK(loaded.count == 0);
    CHECK(parked_ledger_save(&empty));
    struct stat st;
    CHECK(lstat(parked_path, &st) != 0);
    CHECK(errno == ENOENT);

    ParkedLedger ledger;
    parked_ledger_init(&ledger);
    ParkedEntry e1 = make_entry(101, 7001, "com.example.One");
    ParkedEntry e2 = make_entry(102, 7002, "com.example.Two");
    e2.x = 1440.0;
    e2.y = 80.0;
    e2.width = 900.0;
    e2.height = 700.0;
    CHECK(parked_ledger_upsert(&ledger, &e1));
    CHECK(parked_ledger_upsert(&ledger, &e2));
    CHECK(parked_ledger_save(&ledger));

    CHECK(lstat(parked_path, &st) == 0);
    CHECK(S_ISREG(st.st_mode));
    CHECK(st.st_uid == getuid());
    CHECK((st.st_mode & 0777) == 0600);

    char temp_path[PATH_MAX];
    int tn = snprintf(temp_path, sizeof(temp_path), "%s.tmp.%ld",
                      parked_path, (long)getpid());
    CHECK(tn > 0 && (size_t)tn < sizeof(temp_path));
    CHECK(lstat(temp_path, &st) != 0 && errno == ENOENT);

    parked_ledger_init(&loaded);
    CHECK(parked_ledger_load(&loaded));
    CHECK(loaded.count == 2);
    const ParkedEntry *l1 = parked_ledger_find_const(&loaded, 101);
    const ParkedEntry *l2 = parked_ledger_find_const(&loaded, 102);
    CHECK(l1 != NULL);
    CHECK(l2 != NULL);
    if (l1 != NULL) {
        CHECK(l1->pid == 7001);
        CHECK(l1->proc_start_sec == 1700000000ULL);
        CHECK(l1->proc_start_usec == 123456ULL);
        CHECK(strcmp(l1->app_id, "com.example.One") == 0);
        CHECK_NEAR(l1->x, 100.0);
        CHECK_NEAR(l1->height, 600.0);
    }
    if (l2 != NULL) {
        CHECK_NEAR(l2->x, 1440.0);
        CHECK_NEAR(l2->y, 80.0);
        CHECK_NEAR(l2->width, 900.0);
        CHECK_NEAR(l2->height, 700.0);
    }

    parked_ledger_init(&empty);
    CHECK(parked_ledger_save(&empty));
    CHECK(lstat(parked_path, &st) != 0 && errno == ENOENT);

    parked_ledger_init(&loaded);
    CHECK(parked_ledger_load(&loaded));
    CHECK(loaded.count == 0);

    if (old_home_copy != NULL) {
        (void)setenv("HOME", old_home_copy, 1);
        free(old_home_copy);
    } else {
        (void)unsetenv("HOME");
    }
    remove_tree(root);
}

int main(void)
{
    test_upsert_dedup_remove_capacity();
    test_roundtrip_and_sanitize();
    test_parse_malformed();
    test_clamp_restore_point();
    test_save_load_atomic();

    if (failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("All %d parked_ledger checks passed\n", checks);
    return 0;
}
