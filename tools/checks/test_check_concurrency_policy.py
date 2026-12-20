#!/usr/bin/env python3
"""Unit tests for tools/checks/check_concurrency_policy.py."""

import io
import json
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from check_concurrency_policy import PATTERNS, blank_code, main, removed_by_for, render_allowlist, scan_text  # noqa: E402

ALLOWLIST = "tools/checks/concurrency_allowlist.json"


def entry(file, pattern, allowed, justification="baseline at T0", removed_by="AUX", **extra):
    record = {"file": file, "pattern": pattern, "allowed": allowed, "justification": justification, "removed_by": removed_by}
    record.update(extra)
    return record


def names(text, pattern):
    return [match.line for match in scan_text(text, "src/x.cpp") if match.pattern == pattern]


class TempRepo:
    """A throw-away repository root with src/ and the allow-list."""

    def __init__(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name).resolve()
        (self.root / "src").mkdir()

    def close(self):
        self._tmp.cleanup()

    def write(self, rel, text):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def write_allowlist(self, entries, rel=ALLOWLIST):
        return self.write(rel, render_allowlist(entries))

    def read_allowlist(self, rel=ALLOWLIST):
        return json.loads((self.root / rel).read_text(encoding="utf-8"))["entries"]

    def run(self, *args):
        out = io.StringIO()
        with redirect_stdout(out):
            code = main(["--root", str(self.root), *args])
        return code, out.getvalue().splitlines()


class PolicyTestBase(unittest.TestCase):
    def setUp(self):
        self.repo = TempRepo()
        self.addCleanup(self.repo.close)

    def assertLine(self, fragment, lines):
        self.assertTrue(any(fragment in line for line in lines), f"{fragment!r} not in {lines}")


class BlankingTests(unittest.TestCase):
    def test_comments_and_literals_are_blanked_and_lines_kept(self):
        text = (
            "int a; // std::thread x;\n"
            "/* std::mutex m;\n"
            "   thread_pool */ int b;\n"
            'auto s = "std::condition_variable \\" thread_local";\n'
            "char c = '\\'';\n"
            'auto r = R"x(std::promise<int> "quoted" )\n'
            ')x";\n'
            "int n = 1'000'000;\n"
            "#include <boost/asio/thread_pool.hpp>\n"
        )
        code = blank_code(text)
        self.assertEqual(len(code), len(text))
        self.assertEqual([i for i, ch in enumerate(code) if ch == "\n"], [i for i, ch in enumerate(text) if ch == "\n"])
        for word in ("thread", "mutex", "condition_variable", "thread_local", "promise", "quoted", "thread_pool"):
            self.assertNotIn(word, code)
        self.assertIn("int a;", code)
        self.assertIn("int b;", code)
        self.assertIn("int n = 1'000'000;", code)
        self.assertIn("#include", code)

    def test_matches_inside_comments_and_strings_are_not_counted(self):
        text = '// std::thread t;\nconst char *s = "std::mutex m;";\n/* boost::asio::thread_pool p; */\nauto u = u8R"(x.detach())";\n'
        self.assertEqual(scan_text(text, "src/x.cpp"), [])

    def test_line_numbers_survive_multiline_literals_and_comments(self):
        text = 'auto r = R"(\none\ntwo)";\n/*\n*/\nstd::mutex m;\n'
        self.assertEqual(names(text, "mutex"), [6])

    def test_line_comment_continued_by_backslash(self):
        text = "// comment \\\nstd::mutex hidden;\nstd::mutex seen;\n"
        self.assertEqual(names(text, "mutex"), [3])


class PatternTests(unittest.TestCase):
    def check(self, pattern, positive, negative, expected):
        self.assertEqual(len(names(positive, pattern)), expected, positive)
        self.assertEqual(names(negative, pattern), [], negative)

    def test_thread(self):
        self.check(
            "thread",
            "std::thread worker;\nstd::vector<std::thread> workers;\nauto t = std::thread([] {});\nstd::jthread j(f);\nboost::thread b(f);\n"
            "auto r = std::async(std::launch::async, f);\npthread_create(&id, nullptr, f, nullptr);\nboost::thread_group group;\n"
            "auto u = async(launch::async, f);\n_beginthreadex(nullptr, 0, f, nullptr, 0, nullptr);\nCreateThread(nullptr, 0, f, nullptr, 0, nullptr);\n",
            "std::thread::id id;\nstd::this_thread::sleep_for(d);\nauto n = std::thread::hardware_concurrency();\nstd::jthread_like x;\n"
            "boost::thread::id other;\nobject.async(f);\npointer->async(f);\nother::async(f);\nstd::async_like(f);\nCreateThreadpoolWork(f, nullptr, nullptr);\n",
            11,
        )

    def test_detach(self):
        self.check("detach", "worker.detach();\nentry->thread.detach();\nstd::thread(f).detach();\n", "detachAll();\nrelay->detach();\nx.detached();\n", 3)

    def test_thread_pool(self):
        self.check(
            "thread_pool",
            "boost::asio::thread_pool pool(2);\nstd::shared_ptr<boost::asio::thread_pool> p;\n",
            "#include <boost/asio/thread_pool.hpp>\nint threadPoolSize;\nint thread_pool_size;\n",
            2,
        )

    def test_mutex(self):
        self.check(
            "mutex",
            "std::mutex a;\nstd::recursive_mutex b;\nstd::shared_mutex c;\nstd::timed_mutex d;\nstd::recursive_timed_mutex e;\n",
            "boost::mutex a;\nstd::mutex_type b;\nMutex mutex_;\n",
            5,
        )

    def test_condition_variable(self):
        self.check(
            "condition_variable",
            "std::condition_variable cv;\nstd::condition_variable_any any;\n",
            "boost::condition_variable cv;\nint conditionVariable_;\n",
            2,
        )

    def test_thread_local(self):
        self.check("thread_local", "thread_local int slot = 0;\nstatic thread_local Frame *head;\n", "int thread_local_slot;\nint threadLocal;\n", 2)

    def test_thread_id(self):
        self.check(
            "thread_id",
            "auto a = std::this_thread::get_id();\nauto b = this_thread::get_id();\n",
            "std::thread::id id;\nauto c = worker.get_id();\nauto d = boost::this_thread::get_id();\n",
            2,
        )

    def test_future_wait(self):
        self.check(
            "future_wait",
            (
                "auto r = responseFuture.get();\n"
                "if (future->wait_for(t) == ready) {}\n"
                "futures[i].wait();\n"
                "makeFuture(arg(1)).get();\n"
                "std::move(resultFuture).get();\n"
                "self->future_.wait_until(t);\n"
                "auto m = pendingFuture\n    .get();\n"
            ),
            (
                "auto f = promise.get_future();\n"
                "probe_ = promise->get_future().share();\n"
                "if (waitFuture.valid()) {}\n"
                "auto v = result.get();\n"
                "return makeReadyResponseFuture(std::move(x));\n"
                "std::future<int> responseFuture;\n"
                "auto s = std::future_status::ready;\n"
            ),
            7,
        )

    def test_lock_ref_param(self):
        self.check(
            "lock_ref_param",
            "void f(std::unique_lock<std::mutex> &lock);\nvoid g(std::unique_lock< std::mutex >& lock);\n",
            "std::unique_lock<std::mutex> lock(m);\nvoid h(std::unique_lock<std::mutex> &&moved);\nvoid i(std::lock_guard<std::mutex> &guard);\n",
            2,
        )

    def test_manual_unlock(self):
        self.check("manual_unlock", "lock.unlock();\nstateLock.unlock();\nholder->lock_->unlock();\n", "mutex_.unlock();\nlock.release();\nunlocked();\n", 3)

    def test_this_capture(self):
        self.check(
            "this_capture",
            "post([this]() {});\npost([this, id]() {});\npost([&, this]() {});\npost([=, this]() {});\npost([id, this]() {});\n",
            "post([*this]() {});\nauto v = buffer[this->index];\npost([self = shared_from_this()]() {});\npost([&]() {});\n",
            5,
        )

    def test_promise_is_information_only(self):
        self.check("promise", "std::promise<int> p;\nauto q = std::make_shared<std::promise<void>>();\n", "auto f = promise.get_future();\nstd::packaged_task<int()> t;\n", 2)
        enforced = {pattern.name: pattern.enforced for pattern in PATTERNS}
        self.assertFalse(enforced["promise"])
        self.assertEqual(sum(enforced.values()), 11)

    def test_site_lists_from_the_plan(self):
        text = (
            "std::thread deletionThread(f);\n"
            "deletionThread.detach();\n"
            "std::unique_ptr<boost::asio::thread_pool> pool;\n"
            "std::lock_guard<std::mutex> guard(mutex_);\n"
            "jsonrpc::Response response = firstFuturePtr->get();\n"
            "void wait(std::unique_lock<std::mutex> &lock);\n"
            "stateLock.unlock();\n"
            "router_.setOutboundMessageSender([this](const Context &, Message message) -> void {});\n"
            "const std::thread::id currentId = std::this_thread::get_id();\n"
            "thread_local Frame *head = nullptr;\n"
            "std::condition_variable idleCv_;\n"
        )
        found = sorted({match.pattern for match in scan_text(text, "src/x.cpp")})
        self.assertEqual(found, sorted(pattern.name for pattern in PATTERNS if pattern.enforced))


class CheckTests(PolicyTestBase):
    def test_consistent_allowlist_passes(self):
        self.repo.write("src/a.cpp", "std::mutex m;\n")
        self.repo.write_allowlist([entry("src/a.cpp", "mutex", 1)])
        code, lines = self.repo.run()
        self.assertEqual(code, 0)
        self.assertEqual(lines, ["OK: concurrency policy: 1 enforced matches agree with 1 allow-list entries"])

    def test_count_above_entry_fails_and_lists_sites(self):
        self.repo.write("src/a.cpp", "std::mutex first;\nint x;\nstd::mutex second;\n")
        self.repo.write_allowlist([entry("src/a.cpp", "mutex", 1)])
        code, lines = self.repo.run()
        self.assertEqual(code, 1)
        self.assertEqual(
            lines,
            ["src/a.cpp: mutex: 2 matches, allowed 1 (raising an entry needs owner approval)", "src/a.cpp:1: mutex", "src/a.cpp:3: mutex"],
        )

    def test_count_below_entry_fails(self):
        self.repo.write("src/a.cpp", "std::mutex m;\n")
        self.repo.write_allowlist([entry("src/a.cpp", "mutex", 3)])
        code, lines = self.repo.run()
        self.assertEqual(code, 1)
        self.assertEqual(lines, ["src/a.cpp: mutex: 1 matches, allowed 3: lower the entry to 1 in the same commit", "src/a.cpp:1: mutex"])

    def test_zero_count_with_entry_fails(self):
        self.repo.write("src/a.cpp", "int x;\n")
        self.repo.write_allowlist([entry("src/a.cpp", "mutex", 1)])
        code, lines = self.repo.run()
        self.assertEqual(code, 1)
        self.assertEqual(lines, ["src/a.cpp: mutex: 0 matches, allowed 1: delete the entry in the same commit"])

    def test_match_without_entry_fails(self):
        self.repo.write("src/sub/b.hpp", "thread_local int slot;\n")
        self.repo.write_allowlist([])
        code, lines = self.repo.run()
        self.assertEqual(code, 1)
        self.assertEqual(lines, ["src/sub/b.hpp: thread_local: 1 matches and no allow-list entry (adding an entry needs owner approval)", "src/sub/b.hpp:1: thread_local"])

    def test_stale_entry_for_missing_file_fails(self):
        self.repo.write_allowlist([entry("src/gone.cpp", "thread", 2)])
        code, lines = self.repo.run()
        self.assertEqual(code, 1)
        self.assertEqual(lines, ["src/gone.cpp: thread: allowed 2 but the file does not exist: delete the entry in the same commit"])

    def test_entry_with_zero_allowed_fails(self):
        self.repo.write("src/a.cpp", "int x;\n")
        self.repo.write_allowlist([entry("src/a.cpp", "mutex", 0)])
        code, lines = self.repo.run()
        self.assertEqual(code, 1)
        self.assertEqual(lines, ["src/a.cpp: mutex: allowed is 0: delete the entry instead"])

    def test_information_pattern_needs_no_entry(self):
        self.repo.write("src/a.cpp", "std::promise<int> p;\n")
        self.repo.write_allowlist([])
        self.assertEqual(self.repo.run()[0], 0)

    def test_missing_allowlist_fails(self):
        code, lines = self.repo.run()
        self.assertEqual(code, 1)
        self.assertLine("allow-list does not exist", lines)

    def test_malformed_allowlists_fail(self):
        cases = [
            ("not json", "cannot read allow-list"),
            ('{"entries": {}}', 'expected an object with an "entries" list'),
            ('{"entries": [], "extra": 1}', "unknown top-level keys"),
            (json.dumps({"entries": [entry("src/a.cpp", "promise", 1)]}), '"pattern" must be one of'),
            (json.dumps({"entries": [entry("src/a.cpp", "mutex", -1)]}), '"allowed" must be a non-negative integer'),
            (json.dumps({"entries": [entry("src/a.cpp", "mutex", True)]}), '"allowed" must be a non-negative integer'),
            (json.dumps({"entries": [entry("include/a.hpp", "mutex", 1)]}), '"file" must be a relative src/'),
            (json.dumps({"entries": [entry("src/../a.cpp", "mutex", 1)]}), '"file" must be a relative src/'),
            (json.dumps({"entries": [entry("src/a.cpp", "mutex", 1, justification="")]}), '"justification" must be a non-empty string'),
            (json.dumps({"entries": [entry("src/a.cpp", "mutex", 1, removed_by="later")]}), '"removed_by" must be'),
            (json.dumps({"entries": [entry("src/a.cpp", "mutex", 1, approved_by="")]}), '"approved_by" must be a non-empty string'),
            (json.dumps({"entries": [entry("src/a.cpp", "mutex", 1, note="x")]}), "unknown keys ['note']"),
            (json.dumps({"entries": [entry("src/a.cpp", "mutex", 1, moved_from="src/a.cpp")]}), '"moved_from" must be a relative src/'),
            (json.dumps({"entries": [entry("src/a.cpp", "mutex", 1, moved_from="include/a.hpp")]}), '"moved_from" must be a relative src/'),
            (json.dumps({"entries": [entry("src/a.cpp", "mutex", 1), entry("src/a.cpp", "mutex", 1)]}), "duplicate entry"),
            (json.dumps({"entries": [entry("src/b.cpp", "mutex", 1), entry("src/a.cpp", "mutex", 1)]}), "not sorted by file then pattern"),
        ]
        self.repo.write("src/a.cpp", "std::mutex m;\n")
        self.repo.write("src/b.cpp", "std::mutex m;\n")
        for text, fragment in cases:
            with self.subTest(fragment=fragment):
                self.repo.write(ALLOWLIST, text)
                code, lines = self.repo.run()
                self.assertEqual(code, 1)
                self.assertLine(fragment, lines)

    def test_alternative_allowlist_path(self):
        self.repo.write("src/a.cpp", "std::mutex m;\n")
        path = self.repo.write_allowlist([entry("src/a.cpp", "mutex", 1)], rel="elsewhere/list.json")
        self.assertEqual(self.repo.run("--allowlist", str(path))[0], 0)


class GenerateTests(PolicyTestBase):
    def test_generate_keeps_metadata_and_adds_new_entries(self):
        self.repo.write("src/client/a.cpp", "std::mutex m;\nstd::mutex n;\n")
        self.repo.write("src/jsonrpc/router.cpp", "boost::asio::thread_pool pool(1);\n")
        self.repo.write("src/gone_from_tree.cpp", "int x;\n")
        self.repo.write_allowlist(
            [
                entry("src/client/a.cpp", "mutex", 5, justification="guards the queue", removed_by="RT", approved_by="owner 2026-12-06", moved_from="src/client/b.cpp"),
                entry("src/gone_from_tree.cpp", "thread", 1),
            ]
        )
        code, lines = self.repo.run("--generate")
        self.assertEqual(code, 0)
        self.assertEqual(lines, [f"wrote 2 entries to {ALLOWLIST}"])
        self.assertEqual(
            self.repo.read_allowlist(),
            [
                entry("src/client/a.cpp", "mutex", 2, justification="guards the queue", removed_by="RT", approved_by="owner 2026-12-06", moved_from="src/client/b.cpp"),
                entry("src/jsonrpc/router.cpp", "thread_pool", 1, removed_by="RTR"),
            ],
        )
        self.assertEqual(self.repo.run()[0], 0)

    def test_generate_writes_one_entry_per_line_and_is_deterministic(self):
        self.repo.write("src/b.cpp", "std::mutex m;\nthread_local int t;\n")
        self.repo.write("src/a.cpp", "std::thread t;\n")
        self.repo.run("--generate")
        first = (self.repo.root / ALLOWLIST).read_text(encoding="utf-8")
        self.repo.run("--generate")
        self.assertEqual((self.repo.root / ALLOWLIST).read_text(encoding="utf-8"), first)
        lines = first.splitlines()
        self.assertEqual(lines[0], "{")
        self.assertTrue(lines[1].startswith('  "$comment": '))
        self.assertEqual(lines[2:], [
            '  "entries": [',
            '    {"file": "src/a.cpp", "pattern": "thread", "allowed": 1, "justification": "baseline at T0", "removed_by": "AUX"},',
            '    {"file": "src/b.cpp", "pattern": "mutex", "allowed": 1, "justification": "baseline at T0", "removed_by": "AUX"},',
            '    {"file": "src/b.cpp", "pattern": "thread_local", "allowed": 1, "justification": "baseline at T0", "removed_by": "AUX"}',
            "  ]",
            "}",
        ])

    def test_generate_refuses_an_unreadable_allowlist(self):
        self.repo.write("src/a.cpp", "std::mutex m;\n")
        self.repo.write(ALLOWLIST, "not json")
        code, lines = self.repo.run("--generate")
        self.assertEqual(code, 1)
        self.assertLine("cannot read allow-list", lines)
        self.assertEqual((self.repo.root / ALLOWLIST).read_text(encoding="utf-8"), "not json")

    def test_removed_by_table(self):
        cases = {
            "src/runtime/strand.cpp": "keep",
            "src/jsonrpc/router.cpp": "RTR",
            "src/client/stdio_client_transport.cpp": "STD",
            "src/client/client.cpp": "CLI",
            "src/lifecycle/session.cpp": "CLI",
            "src/transport/stdio.cpp": "STD",
            "src/transport/streamable_http_client_transport.cpp": "HCL",
            "src/transport/http/client.cpp": "HCL",
            "src/transport/http/http_client_runtime.cpp": "HCL",
            "src/transport/http/runtime.cpp": "HSV",
            "src/transport/http/server.cpp": "HSV",
            "src/server/stdio_runner.cpp": "STD",
            "src/server/streamable_http_runner.cpp": "HSV",
            "src/server/combined_runner.cpp": "HSV",
            "src/server/server.cpp": "SRV",
            "src/util/tasks.cpp": "SRV",
            "src/auth/oauth_client.cpp": "AUX",
            "src/schema/validator.cpp": "AUX",
            "src/transport/other.cpp": "AUX",
        }
        for path, package in cases.items():
            with self.subTest(path=path):
                self.assertEqual(removed_by_for(path), package)


class AgainstTests(PolicyTestBase):
    def setUp(self):
        super().setUp()
        self.repo.write("src/a.cpp", "std::mutex a;\nstd::mutex b;\n")
        self.repo.write("src/b.cpp", "std::thread t;\n")
        self.old = self.repo.write_allowlist([entry("src/a.cpp", "mutex", 1)], rel="old.json")

    def against(self, entries):
        self.repo.write_allowlist(entries)
        return self.repo.run("--against", str(self.old))

    def test_raised_and_added_entries_fail_without_approval(self):
        code, lines = self.against([entry("src/a.cpp", "mutex", 2), entry("src/b.cpp", "thread", 1)])
        self.assertEqual(code, 1)
        self.assertEqual(
            lines,
            [
                'src/a.cpp: mutex: allowed raised from 1 to 2 against old.json without "approved_by" owner approval',
                'src/b.cpp: thread: entry is new against old.json and has no "approved_by" owner approval',
            ],
        )

    def test_approved_entries_pass(self):
        code, lines = self.against(
            [entry("src/a.cpp", "mutex", 2, approved_by="owner, MR !12"), entry("src/b.cpp", "thread", 1, approved_by="owner, MR !12")]
        )
        self.assertEqual((code, lines[0][:3]), (0, "OK:"))

    def test_raise_with_unchanged_approval_fails(self):
        self.old = self.repo.write_allowlist([entry("src/a.cpp", "mutex", 1, approved_by="owner, MR !3")], rel="old.json")
        code, lines = self.against([entry("src/a.cpp", "mutex", 2, approved_by="owner, MR !3"), entry("src/b.cpp", "thread", 1, approved_by="owner")])
        self.assertEqual(code, 1)
        self.assertEqual(lines, ['src/a.cpp: mutex: allowed raised from 1 to 2 against old.json but "approved_by" is unchanged: record the approval of this raise'])

    def test_lowered_entry_passes(self):
        self.old = self.repo.write_allowlist([entry("src/a.cpp", "mutex", 4), entry("src/b.cpp", "thread", 1)], rel="old.json")
        code, _ = self.against([entry("src/a.cpp", "mutex", 2), entry("src/b.cpp", "thread", 1)])
        self.assertEqual(code, 0)

    def test_against_needs_check_mode(self):
        with self.assertRaises(SystemExit) as raised, redirect_stdout(io.StringIO()), mock.patch("sys.stderr", io.StringIO()):
            main(["--root", str(self.repo.root), "--list", "--against", str(self.old)])
        self.assertEqual(raised.exception.code, 2)


class MoveTests(PolicyTestBase):
    """An entry new against OLD needs no approval when its sites moved from an entry of OLD (moved_from)."""

    def setUp(self):
        super().setUp()
        self.old = self.repo.write_allowlist([entry("src/old.cpp", "mutex", 1)], rel="old.json")

    def against(self, entries):
        self.repo.write_allowlist(entries)
        return self.repo.run("--against", str(self.old))

    def test_a_move_that_keeps_the_count_passes_without_approval(self):
        self.repo.write("src/new.cpp", "std::mutex m;\n")
        code, lines = self.against([entry("src/new.cpp", "mutex", 1, moved_from="src/old.cpp")])
        self.assertEqual((code, lines[0][:3]), (0, "OK:"))

    def test_a_move_that_raises_the_count_needs_approval(self):
        self.repo.write("src/new.cpp", "std::mutex m;\nstd::mutex n;\n")
        code, lines = self.against([entry("src/new.cpp", "mutex", 2, moved_from="src/old.cpp")])
        self.assertEqual(code, 1)
        self.assertEqual(
            lines,
            [
                'src/new.cpp: mutex: entry is new against old.json and moved from src/old.cpp, but what moved from there and the 0 '
                'still allowed there exceed its 1 in old.json; it has no "approved_by" owner approval'
            ],
        )
        code, _ = self.against([entry("src/new.cpp", "mutex", 2, moved_from="src/old.cpp", approved_by="owner, MR !20")])
        self.assertEqual(code, 0)

    def test_a_move_whose_source_keeps_its_full_count_needs_approval(self):
        self.repo.write("src/old.cpp", "std::mutex m;\n")
        self.repo.write("src/new.cpp", "std::mutex m;\n")
        code, lines = self.against([entry("src/new.cpp", "mutex", 1, moved_from="src/old.cpp"), entry("src/old.cpp", "mutex", 1)])
        self.assertEqual(code, 1)
        self.assertEqual(
            lines,
            [
                'src/new.cpp: mutex: entry is new against old.json and moved from src/old.cpp, but what moved from there and the 1 '
                'still allowed there exceed its 1 in old.json; it has no "approved_by" owner approval'
            ],
        )

    def test_a_move_from_an_entry_old_does_not_have_needs_approval(self):
        self.old = self.repo.write_allowlist([entry("src/old.cpp", "thread", 1)], rel="old.json")
        self.repo.write("src/new.cpp", "std::mutex m;\n")
        code, lines = self.against([entry("src/new.cpp", "mutex", 1, moved_from="src/old.cpp")])
        self.assertEqual(code, 1)
        self.assertEqual(
            lines,
            [
                'src/new.cpp: mutex: entry is new against old.json, which has no mutex entry for its "moved_from" src/old.cpp, '
                'and has no "approved_by" owner approval'
            ],
        )

    def test_moves_from_one_source_are_counted_together(self):
        self.repo.write("src/first.cpp", "std::mutex m;\n")
        self.repo.write("src/second.cpp", "std::mutex m;\n")
        code, lines = self.against([entry("src/first.cpp", "mutex", 1, moved_from="src/old.cpp"), entry("src/second.cpp", "mutex", 1, moved_from="src/old.cpp")])
        self.assertEqual(code, 1)
        self.assertEqual([line.split(":")[0] for line in lines], ["src/first.cpp", "src/second.cpp"])

    def test_a_partial_move_passes_when_both_counts_fit_the_old_one(self):
        self.old = self.repo.write_allowlist([entry("src/old.cpp", "mutex", 3)], rel="old.json")
        self.repo.write("src/old.cpp", "std::mutex m;\n")
        self.repo.write("src/new.cpp", "std::mutex m;\nstd::mutex n;\n")
        code, _ = self.against([entry("src/new.cpp", "mutex", 2, moved_from="src/old.cpp"), entry("src/old.cpp", "mutex", 1)])
        self.assertEqual(code, 0)


class RecordTests(PolicyTestBase):
    """--record: the policy record with the named checks that the L7 lane's evidence record resolves."""

    def setUp(self):
        super().setUp()
        self.repo.write("src/a.cpp", "std::mutex m;\nauto f = [this]() {};\n")
        self.target = self.repo.root / "out" / "policy.json"
        self.kept = [entry("src/a.cpp", "mutex", 1, removed_by="keep"), entry("src/a.cpp", "this_capture", 1, removed_by="keep")]

    def record(self, *args):
        code, lines = self.repo.run("--record", str(self.target), *args)
        return code, lines, json.loads(self.target.read_text(encoding="utf-8"))

    def results(self, record):
        return {name: check["result"] for name, check in record["checks"].items()}

    def test_a_tree_that_equals_its_kept_allowlist_passes(self):
        self.repo.write_allowlist(self.kept)
        code, lines, record = self.record()
        self.assertEqual(code, 0)
        self.assertEqual(lines[0], "wrote the policy record out/policy.json: record-equals-target pass, this-capture-listed pass")
        self.assertEqual(record["checks"], {"record-equals-target": {"result": "pass", "problems": []}, "this-capture-listed": {"result": "pass", "problems": []}})
        self.assertEqual(record["total_enforced"], 2)
        self.assertEqual(record["patterns"]["this_capture"]["files"], {"src/a.cpp": 1})

    def test_a_policy_mismatch_yields_a_failing_record(self):
        self.repo.write("src/a.cpp", "std::mutex m;\nstd::mutex n;\nauto f = [this]() {};\n")
        self.repo.write_allowlist(self.kept)
        code, lines, record = self.record()
        self.assertEqual(code, 1)
        self.assertEqual(self.results(record), {"record-equals-target": "fail", "this-capture-listed": "pass"})
        self.assertEqual(
            record["checks"]["record-equals-target"]["problems"],
            ["src/a.cpp: mutex: 2 matches, allowed 1 (raising an entry needs owner approval)", "src/a.cpp:1: mutex", "src/a.cpp:2: mutex"],
        )
        self.assertLine("src/a.cpp: mutex: 2 matches, allowed 1", lines)

    def test_an_entry_not_labelled_keep_fails_the_target_although_check_mode_passes(self):
        self.repo.write_allowlist([entry("src/a.cpp", "mutex", 1, removed_by="SRV"), entry("src/a.cpp", "this_capture", 1, removed_by="keep")])
        self.assertEqual(self.repo.run()[0], 0)
        code, lines, record = self.record()
        self.assertEqual(code, 1)
        self.assertEqual(self.results(record), {"record-equals-target": "fail", "this-capture-listed": "pass"})
        message = "src/a.cpp: mutex: removed_by is 'SRV': every entry of the target allow-list is labelled \"keep\""
        self.assertEqual(record["checks"]["record-equals-target"]["problems"], [message])
        self.assertIn(message, lines)

    def test_an_unlisted_capture_of_this_fails_both_checks(self):
        self.repo.write_allowlist(self.kept[:1])
        code, _, record = self.record()
        self.assertEqual(code, 1)
        expected = ["src/a.cpp: this_capture: 1 matches and no allow-list entry (adding an entry needs owner approval)", "src/a.cpp:2: this_capture"]
        self.assertEqual(record["checks"]["this-capture-listed"], {"result": "fail", "problems": expected})
        self.assertEqual(record["checks"]["record-equals-target"]["problems"], expected)

    def test_against_adds_the_approval_check(self):
        old = self.repo.write_allowlist(self.kept[:1], rel="old.json")
        self.repo.write_allowlist(self.kept)
        code, _, record = self.record("--against", str(old))
        self.assertEqual(code, 1)
        self.assertEqual(
            record["checks"]["no-unapproved-entry"],
            {
                "result": "fail",
                "against": "old.json",
                "problems": ['src/a.cpp: this_capture: entry is new against old.json and has no "approved_by" owner approval'],
            },
        )
        self.assertEqual(self.results(record)["record-equals-target"], "pass")
        self.repo.write_allowlist([self.kept[0], dict(self.kept[1], approved_by="owner, MR !21")])
        code, _, record = self.record("--against", str(old))
        self.assertEqual(code, 0)
        self.assertEqual(record["checks"]["no-unapproved-entry"], {"result": "pass", "against": "old.json", "problems": []})

    def test_a_missing_allowlist_fails_every_check(self):
        old = self.repo.write_allowlist(self.kept, rel="old.json")
        code, _, record = self.record("--against", str(old))
        self.assertEqual(code, 1)
        self.assertEqual(set(self.results(record).values()), {"fail"})
        self.assertTrue(all("allow-list does not exist" in check["problems"][0] for check in record["checks"].values()))

    def test_record_needs_check_mode(self):
        with self.assertRaises(SystemExit) as raised, redirect_stdout(io.StringIO()), mock.patch("sys.stderr", io.StringIO()):
            main(["--root", str(self.repo.root), "--json", "--record", str(self.target)])
        self.assertEqual(raised.exception.code, 2)


class OutputTests(PolicyTestBase):
    def setUp(self):
        super().setUp()
        self.repo.write("src/z.cpp", "std::promise<int> p;\nstd::mutex m;\n")
        self.repo.write("src/a/b.hpp", "  std::thread  worker;  \n// std::mutex in a comment\nstd::mutex m; std::mutex n;\n")

    def test_json_shape(self):
        code, lines = self.repo.run("--json")
        self.assertEqual(code, 0)
        record = json.loads("\n".join(lines))
        self.assertEqual(sorted(record), ["patterns", "total_enforced"])
        self.assertEqual(sorted(record["patterns"]), sorted(pattern.name for pattern in PATTERNS))
        self.assertEqual(record["patterns"]["mutex"], {"total": 3, "enforced": True, "files": {"src/a/b.hpp": 2, "src/z.cpp": 1}})
        self.assertEqual(record["patterns"]["promise"], {"total": 1, "enforced": False, "files": {"src/z.cpp": 1}})
        self.assertEqual(record["patterns"]["detach"], {"total": 0, "enforced": True, "files": {}})
        self.assertEqual(record["total_enforced"], 4)

    def test_json_is_deterministic_and_written_to_a_path(self):
        first = self.repo.run("--json")[1]
        self.assertEqual(self.repo.run("--json")[1], first)
        target = self.repo.root / "out" / "policy.json"
        target.parent.mkdir()
        self.assertEqual(self.repo.run("--json", str(target)), (0, []))
        self.assertEqual(target.read_text(encoding="utf-8").splitlines(), first)

    def test_list_prints_every_match_sorted(self):
        code, lines = self.repo.run("--list")
        self.assertEqual(code, 0)
        self.assertEqual(
            lines,
            [
                "src/a/b.hpp:1: thread: std::thread  worker;",
                "src/a/b.hpp:3: mutex: std::mutex m; std::mutex n;",
                "src/a/b.hpp:3: mutex: std::mutex m; std::mutex n;",
                "src/z.cpp:1: promise: std::promise<int> p;",
                "src/z.cpp:2: mutex: std::mutex m;",
            ],
        )
        self.assertEqual(self.repo.run("--list")[1], lines)

    def test_missing_src_fails(self):
        (self.repo.root / "src" / "z.cpp").unlink()
        (self.repo.root / "src" / "a" / "b.hpp").unlink()
        (self.repo.root / "src" / "a").rmdir()
        (self.repo.root / "src").rmdir()
        code, lines = self.repo.run("--list")
        self.assertEqual(code, 1)
        self.assertLine("no src/ directory to scan", lines)


if __name__ == "__main__":
    unittest.main()
