#define _XOPEN_SOURCE 700
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "ide/python/pytest.h"
#include "../test_support.h"

#include <time.h>

static void pump(struct wsap_pytest *run)
{
    assert(run && run->io && wsap_pytest_fd(run) >= 0);
    for (int i = 0; i < 10000; ++i) {
        if (wsap_pytest_poll(run) && !run->io) {
            assert(wsap_pytest_fd(run) < 0 && !wsap_pytest_needs_poll(run));
            assert(!wsap_pytest_poll(run));
            return;
        }
        nanosleep(&(struct timespec){0, 1000000L}, NULL);
    }
    assert(0 && "pytest worker timed out");
}

static int worker(int argc, char **argv)
{
    assert((argc == 6 || argc == 7) && !strcmp(argv[2], "-c") && strstr(argv[3], "pytest.main"));
    assert(strstr(argv[4], "test file.py"));
    const char *line = argv[5];
    if (!strcmp(line, "discover")) {
        assert(argc == 7 && !strcmp(argv[6], "2"));
        puts("{\"event\":\"collected\",\"count\":2}");
        puts("{\"event\":\"test\",\"id\":\"test_file.py::test_n[one]\",\"status\":\"discovered\","
             "\"line\":1,\"params\":\"n=1\",\"message\":\"\"}");
        puts("{\"event\":\"test\",\"id\":\"test_file.py::test_n[two]\",\"status\":\"discovered\","
             "\"line\":1,\"params\":\"n=2\",\"message\":\"\"}");
        puts("{\"event\":\"finished\",\"message\":\"\"}");
        return 0;
    }
    assert(argc == 6);
    if (!strcmp(line, "case")) {
        char data[128];
        assert(fgets(data, sizeof(data), stdin) &&
               !strcmp(data, "{\"id\":\"test_file.py::test_n[two]\",\"params\":\"n=2\",\"project\":false}"));
        puts("{\"event\":\"collected\",\"count\":1}");
        puts("{\"event\":\"test\",\"id\":\"test_file.py::test_n[two]\",\"status\":\"passed\","
             "\"line\":1,\"params\":\"n=2\",\"message\":\"\"}");
        puts("{\"event\":\"finished\",\"message\":\"\"}");
        return 0;
    }
    if (!strcmp(line, "1")) {
        puts("not a worker event");
        return 1;
    }
    if (!strcmp(line, "2")) {
        fputs("{\"event\":", stdout);
        return 1;
    }
    if (!strcmp(line, "3")) {
        for (int i = 0; i < 300 * 1024; ++i) putchar('a');
        return 0;
    }
    if (!strcmp(line, "4")) {
        for (;;) nanosleep(&(struct timespec){1, 0}, NULL);
    }
    if (!strcmp(line, "5")) {
        puts("{\"event\":\"collection\",\"id\":\"file.py\",\"status\":\"failed\","
             "\"line\":2,\"ms\":0,\"message\":\"syntax\"}");
    } else if (!strcmp(line, "-1")) {
        /* Enough IDs to fill the pipe. Only failures belong in this JSON list. */
        char data[128];
        const char prefix[] = "[\"test_case[\\\"0\\\"]\",";
        assert(fgets(data, sizeof(data), stdin) && !strncmp(data, prefix, sizeof(prefix) - 1));
        size_t n = strlen(data);
        int ch, last = 0;
        while ((ch = getchar()) != EOF) {
            last = ch;
            ++n;
        }
        assert(n > 65536 && last == ']');
        puts("{\"event\":\"collected\",\"count\":1}");
        puts("{\"event\":\"test\",\"id\":\"fixed\",\"status\":\"passed\","
             "\"line\":1,\"ms\":0.3,\"message\":\"\"}");
    } else {
        assert(!strcmp(line, "0"));
        puts("{\"event\":\"collected\",\"count\":4097}");
        puts("{\"event\":\"test\",\"id\":\"skip\",\"status\":\"skipped\","
             "\"line\":2,\"ms\":0.1,\"message\":\"No network\"}");
        for (int i = 0; i < 4096; ++i)
            printf("{\"event\":\"test\",\"id\":\"test_case[\\\"%d\\\"]\",\"status\":\"failed\","
                   "\"line\":17,\"ms\":5.1,\"message\":\"bad\\noutput\"}\n", i);
    }
    puts("{\"event\":\"finished\",\"message\":\"\"}");
    return 0;
}

static void discovery_tests(const char *root, const char *python)
{
    char config[PATH_MAX], suite[PATH_MAX], path[PATH_MAX], marker[PATH_MAX], ignored[PATH_MAX];
    test_path_join(config, sizeof(config), root, "pytest.ini");
    test_path_join(suite, sizeof(suite), root, "test cases");
    test_mkdir_p(suite);
    test_path_join(path, sizeof(path), suite, "test_cart.py");
    test_path_join(marker, sizeof(marker), root, "executed");
    test_path_join(ignored, sizeof(ignored), root, "test_ignored.py");
    test_write_string(config, "[pytest]\ntestpaths = \"test cases\"\n");
    char nested[PATH_MAX];
    test_path_join(nested, sizeof(nested), suite, "pytest.ini");
    test_write_string(nested, "[pytest]\naddopts = -k unrelated\n");
    test_write_string(ignored, "raise RuntimeError('ignored by testpaths')\n");
    test_write_string(path,
        "from pathlib import Path\n"
        "import pytest\n"
        "class TestCart:\n"
        "    @pytest.mark.parametrize('currency,scale', [\n"
        "        pytest.param('EUR', 100, id='euros'),\n"
        "        pytest.param('JPY', 1, id=\"yen :: 'case' [2]\"),\n"
        "    ])\n"
        "    def test_prices(self, currency, scale):\n"
        "        with Path('executed').open('a') as log:\n"
        "            print(currency, scale, file=log)\n"
        "        assert scale == 1\n"
        "def test_unrelated(): raise RuntimeError('wrong test')\n");
    assert(!wsap_pytest_discover(root, NULL, python, NULL, 1));
    struct wsap_pytest *run = wsap_pytest_discover(root, NULL, python, NULL, 0);
    pump(run);
    assert(run->discovery && !run->path && !run->message[0]);
    assert(run->count == 3 && run->total == 3 && !run->passed && !run->failed && !run->skipped);
    assert(run->items[0].status == WSAP_TEST_DISCOVERED && run->items[0].line == 4);
    assert(!strcmp(wsap_pytest_path(run, 1), path) && !wsap_pytest_path(run, 3));
    assert(strstr(run->items[1].id, "TestCart::test_prices[yen :: 'case' [2]]"));
    assert(!strcmp(run->items[1].params, "currency='JPY'\nscale=1") && !run->items[2].params);
    assert(access(marker, F_OK) != 0);
    assert(!wsap_pytest_run_case(run, 3, python, NULL));
    assert(wsap_pytest_run_case(run, 1, python, NULL));
    assert(wsap_pytest_active_case(run) == 1 && !wsap_pytest_run_case(run, 0, python, NULL));
    pump(run);
    assert(wsap_pytest_active_case(run) == SIZE_MAX && !run->message[0]);
    assert(run->count == 3 && run->total == 3 && run->passed == 1 && !run->failed);
    assert(run->items[0].status == WSAP_TEST_DISCOVERED && run->items[1].status == WSAP_TEST_PASSED);
    assert(!strcmp(wsap_pytest_path(run, 1), path));
    FILE *log = fopen(marker, "r");
    char data[128];
    assert(log && fgets(data, sizeof(data), log) && !strcmp(data, "JPY 1\n") && fgetc(log) == EOF);
    fclose(log);
    assert(wsap_pytest_run_case(run, 0, python, NULL));
    pump(run);
    assert(run->failed == 1 && run->passed == 1 && run->items[0].line == 11);
    struct wsap_pytest *failed = wsap_pytest_start(root, NULL, python, NULL, 0, run);
    pump(failed);
    assert(failed->failed == 1 && failed->count == 1 && strstr(failed->items[0].id, "[euros]"));
    assert(!strcmp(wsap_pytest_path(failed, 0), path));
    wsap_pytest_free(failed);
    assert(remove(marker) == 0);
    assert(remove(nested) == 0);

    struct wsap_pytest *cursor = wsap_pytest_discover(root, path, python, NULL, 5);
    pump(cursor);
    assert(cursor->count == 2 && !strcmp(cursor->items[1].id, run->items[1].id));
    wsap_pytest_free(cursor);
    assert(access(marker, F_OK) != 0);
    test_write_string(path,
        "from pathlib import Path\n"
        "import pytest\n"
        "class TestCart:\n"
        "    @pytest.mark.parametrize('currency,scale', [('USD', 100)], ids=[\"yen :: 'case' [2]\"])\n"
        "    def test_prices(self, currency, scale): Path('executed').touch()\n");
    assert(wsap_pytest_run_case(run, 1, python, NULL));
    pump(run);
    assert(access(marker, F_OK) != 0 && strstr(run->message, "Discover"));
    assert(run->passed == 1 && !strcmp(run->items[1].params, "currency='JPY'\nscale=1"));
    test_write_string(path,
        "from pathlib import Path\n"
        "class TestCart:\n"
        "    def test_prices(self): Path('executed').touch()\n");
    assert(wsap_pytest_run_case(run, 1, python, NULL));
    pump(run);
    assert(strstr(run->message, "Discover") && access(marker, F_OK) != 0);
    assert(run->passed == 1 && run->failed == 1 && run->count == 3);
    wsap_pytest_free(run);

    test_write_string(path, "# changed\ndef invalid(\n");
    run = wsap_pytest_discover(root, NULL, python, NULL, 0);
    pump(run);
    assert(run->count == 1 && run->items[0].collection && run->items[0].line == 2);
    assert(!strcmp(wsap_pytest_path(run, 0), path) && !wsap_pytest_run_case(run, 0, python, NULL));
    test_write_string(path, "def test_fixed(): open('executed', 'w').close()\n");
    failed = wsap_pytest_start(root, NULL, python, NULL, 0, run);
    wsap_pytest_free(run);
    pump(failed);
    assert(failed->discovery && failed->count == 1 && !failed->failed && access(marker, F_OK) != 0);
    wsap_pytest_free(failed);

    test_write_string(path,
        "from pathlib import Path\n"
        "import pytest\n"
        "class Token:\n"
        "    def __repr__(self):\n"
        "        Path('executed').touch()\n"
        "        return 'changed the test input'\n"
        "@pytest.mark.parametrize('data', [[Token(), {'n': 17}]], ids=['custom'])\n"
        "def test_data(data): assert not Path('executed').exists()\n");
    run = wsap_pytest_discover(root, path, python, NULL, 0);
    pump(run);
    assert(run->count == 1 && access(marker, F_OK) != 0);
    assert(!strcmp(run->items[0].params, "data=[<Token>, {'n': 17}]"));
    assert(wsap_pytest_run_case(run, 0, python, NULL));
    pump(run);
    assert(run->passed == 1 && access(marker, F_OK) != 0);
    wsap_pytest_free(run);
}

static void real_tests(const char *root, const char *python)
{
    char path[PATH_MAX];
    test_path_join(path, sizeof(path), root, "test_score.py");
    test_write_string(path,
        "import pytest\n"
        "class TestBox:\n"
        "    @pytest.mark.parametrize('n', [0, 2], ids=['zero', 'two words'])\n"
        "    def test_points(self, n):\n"
        "        print('debug text\\0end')\n"
        "        assert n == 0\n"
        "    @pytest.mark.skip(reason='later')\n"
        "    def test_skip(self): pass\n"
        "def test_ok(): pass\n");
    struct wsap_pytest *run = wsap_pytest_start(root, path, python, NULL, 0, NULL);
    pump(run);
    assert(!run->message[0] && run->total == 4 && run->count == 4);
    assert(run->passed == 2 && run->failed == 1 && run->skipped == 1);
    assert(run->items[1].status == WSAP_TEST_FAILED && run->items[1].line == 6);
    assert(strstr(run->items[1].id, "TestBox::test_points[two words]"));
    assert(strstr(run->items[1].message, "assert") && strstr(run->items[1].message, "debug text\\0end"));
    assert(strstr(run->items[2].message, "later"));
    struct wsap_pytest *rerun = wsap_pytest_start(root, path, python, NULL, 0, run);
    wsap_pytest_free(run);
    pump(rerun);
    assert(rerun->total == 1 && rerun->failed == 1);
    assert(strstr(rerun->items[0].id, "[two words]"));
    wsap_pytest_free(rerun);

    /* A distributed worker reports outcomes by ID without a local collection
     * or a preview of the inputs. The original ID still selects a single case. */
    run = calloc(1, sizeof(*run));
    assert(run);
    run->root = strdup(root);
    run->path = strdup(path);
    run->count = run->capacity = run->passed = 1;
    run->items = calloc(1, sizeof(*run->items));
    assert(run->items);
    run->items[0].id = strdup("test_score.py::TestBox::test_points[zero]");
    assert(wsap_pytest_run_case(run, 0, python, NULL));
    pump(run);
    assert(!run->message[0] && run->passed == 1 && run->items[0].line == 3);
    wsap_pytest_free(run);
    for (uint32_t i = 3; i <= 6; i += 3) {
        run = wsap_pytest_start(root, path, python, NULL, i, NULL);
        pump(run);
        assert(run->count == 2 && run->failed == 1 && run->passed == 1);
        wsap_pytest_free(run);
    }
    run = wsap_pytest_start(root, path, python, NULL, 1, NULL);
    pump(run);
    assert(!run->count && strstr(run->message, "cursor"));
    wsap_pytest_free(run);

    test_write_string(path, "# changed\ndef broken(\n");
    run = wsap_pytest_start(root, path, python, NULL, 0, NULL);
    pump(run);
    assert(run->failed == 1 && run->items[0].collection && run->items[0].line == 2);
    wsap_pytest_free(run);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "-u")) return worker(argc, argv);
    const struct wsap_test_result row = {
        .id = "test_prices.py::test_cart[one]", .params = "count=100\nlabel='two words'\nactive=True",
    };
    assert(wsap_pytest_matches(&row, NULL) && wsap_pytest_matches(&row, "  "));
    assert(wsap_pytest_matches(&row, "PRICES count=100 label='two words' active=true"));
    assert(wsap_pytest_matches(&row, "count=100 words") && wsap_pytest_matches(&row, "label=\"two words\""));
    assert(!wsap_pytest_matches(&row, "count=1") && !wsap_pytest_matches(&row, "label=two"));
    assert(!wsap_pytest_matches(&row, "unknown=True") && !wsap_pytest_matches(&row, "active=False"));
    assert(!wsap_pytest_poll(NULL) && !wsap_pytest_needs_poll(NULL));
    wsap_pytest_free(NULL);
    char root[PATH_MAX], self[PATH_MAX], path[PATH_MAX];
    test_temp_dir_create(root, sizeof(root), "pytest");
    test_env_isolate(root);
    assert(realpath(argv[0], self));
    test_path_join(path, sizeof(path), root, "test file.py");
    assert(!wsap_pytest_start(root, path, "", NULL, 0, NULL));
    struct wsap_pytest *run = wsap_pytest_start(root, path, self, NULL, 0, NULL);
    pump(run);
    assert(!run->message[0] && run->failed == 4096 && run->skipped == 1 && run->count == 4097);
    assert(run->items[1].line == 17 && !strcmp(run->items[1].message, "bad\noutput"));
    assert(!wsap_pytest_start(root, "other.py", self, NULL, 0, run));
    struct wsap_pytest *rerun = wsap_pytest_start(root, path, self, NULL, 0, run);
    wsap_pytest_free(run);
    assert(wsap_pytest_needs_poll(rerun));
    pump(rerun);
    assert(!rerun->message[0] && rerun->passed == 1 && !rerun->failed);
    assert(!wsap_pytest_start(root, path, self, NULL, 0, rerun));
    wsap_pytest_free(rerun);

    for (uint32_t i = 1; i <= 3; ++i) {
        run = wsap_pytest_start(root, path, self, NULL, i, NULL);
        pump(run);
        assert(run->message[0] && !run->count);
        wsap_pytest_free(run);
    }
    run = wsap_pytest_start(root, path, self, NULL, 4, NULL);
    assert(run && run->io);
    wsap_pytest_cancel(run);
    assert(run->canceled && !run->io && strstr(run->message, "canceled"));
    wsap_pytest_free(run);
    run = wsap_pytest_start(root, path, self, NULL, 5, NULL);
    pump(run);
    assert(run->failed && run->items[0].collection);
    rerun = wsap_pytest_start(root, path, self, NULL, 0, run);
    wsap_pytest_free(run);
    pump(rerun);
    assert(rerun->failed == 4096);
    wsap_pytest_free(rerun);
    run = wsap_pytest_discover(root, path, self, NULL, 2);
    pump(run);
    assert(run->discovery && run->count == 2 && !run->passed);
    assert(!strcmp(run->items[1].params, "n=2") && !strcmp(wsap_pytest_path(run, 0), path));
    for (int i = 0; i < 2; ++i) {
        assert(wsap_pytest_run_case(run, 1, self, NULL));
        pump(run);
        assert(!run->message[0] && run->passed == 1 && run->count == 2 && run->total == 2);
        assert(run->items[0].status == WSAP_TEST_DISCOVERED && run->items[1].status == WSAP_TEST_PASSED);
    }
    wsap_pytest_free(run);
    const char *python = getenv("WSAP_TEST_PYTHON");
    if (python && *python) {
        real_tests(root, python);
        discovery_tests(root, python);
    }
    test_temp_dir_remove(root);
    return 0;
}
