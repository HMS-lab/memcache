#!/usr/bin/env python3
# Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
# MemCache_Hybrid is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#          http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.

"""Exercise profiling handshakes with real subprocesses, without native/BCC dependencies."""

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import signal
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest import mock


def load_runner():
    """Replace only optional database/config integrations, which these tests do not exercise."""
    spec = importlib.util.spec_from_file_location("bench_runner", Path(__file__).with_name("runner.py"))
    module = importlib.util.module_from_spec(spec)
    with mock.patch.dict(sys.modules, {name: mock.MagicMock() for name in ("yaml", "pymongo", "pymongo.errors")}):
        spec.loader.exec_module(module)
    return module


RUNNER = load_runner()


class ConfigTagTest(unittest.TestCase):
    # Accept an omitted tag, and reject duplicate tags and values that are not nonempty strings.
    def test_validate_optional_tag(self):
        import yaml

        config = "bench: {}\niterations: {}\n"
        with mock.patch.object(RUNNER, "yaml", yaml):
            self.assertNotIn("tag", RUNNER.load_config(config))
            self.assertEqual(RUNNER.load_config(config + 'tag: "2026-12-10"\n')["tag"], "2026-12-10")
            for value in ("null", '""', "true", "42", "[baseline]", "{name: baseline}"):
                with self.subTest(value=value), self.assertRaisesRegex(ValueError, "tag must be a nonempty string"):
                    RUNNER.load_config(config + f"tag: {value}\n")
            with self.assertRaisesRegex(ValueError, "duplicate section 'tag'"):
                RUNNER.load_config(config + "tag: baseline\ntag: candidate\n")


class WorkloadGeneratorTest(unittest.TestCase):
    # Forward an explicit generator and keep commands for older binaries compatible when it is omitted.
    def test_optional_generator_is_forwarded(self):
        values = {name: default for name, _, _, default, _ in RUNNER.PARAMS}
        values.update(completion_mode="poll", numa_mem="none", meta_numa=None, worker_numa=None)
        cfg = {"bench": {"binary": "bench"}}
        for generator in (None, "legacy"):
            with self.subTest(generator=generator):
                if generator is not None:
                    values["workload_generator"] = generator
                iterations = RUNNER.parse_iterations({"read-heavy": values})
                args = SimpleNamespace(**iterations["read-heavy"], perf=False, perf_target="meta")
                command = RUNNER.build_command(cfg, args)
                if generator is None:
                    self.assertNotIn("--workload-generator", command)
                else:
                    self.assertEqual(command[command.index("--workload-generator") + 1], generator)

    def test_nested_examples_validate_and_forward(self):
        import yaml

        with mock.patch.object(RUNNER, "yaml", yaml):
            cfg = RUNNER.load_config(Path(__file__).with_name("config.example.yml").read_text(encoding="utf-8"))
        iterations = RUNNER.parse_iterations(cfg["iterations"])
        def command_for(name):
            args = SimpleNamespace(**iterations[name], perf=False, perf_target="meta")
            return RUNNER.build_command({"bench": {"binary": "bench"}}, args)

        legacy = command_for("legacy")
        self.assertNotIn("--workload-generator", legacy)
        mixed = command_for("moving-zipf-mixed")
        self.assertEqual(mixed[mixed.index("--workload-generator") + 1], "randrw")
        self.assertEqual(mixed[mixed.index("--zipf-theta") + 1], "0.9")
        self.assertEqual(mixed[mixed.index("--hot-shift-keys") + 1], "2000")
        self.assertNotIn("-r", command_for("uniform-read"))
        self.assertNotIn("--hot-shift-keys", command_for("moving-zipf-write"))

    def test_nested_distribution_rejects_invalid_values(self):
        workload = {"mode": "randread", "keyspace": 8, "warmup": 4}
        for distribution in (
            {"type": "zipf", "hot_shift_ms": 2},
            {"type": "zipf", "theta": float("inf"), "hot_shift_ms": 2},
            {"type": "zipf", "theta": 1, "hot_shift_ms": 0},
            {"type": "zipf", "theta": 1, "hot_shift_ms": 2, "hot_shift_keys": 8},
            {"type": "uniform", "theta": 1},
        ):
            with self.subTest(distribution=distribution), self.assertRaises(ValueError):
                RUNNER.validate_workload({**workload, "distribution": distribution}, 8, "workload")
        with self.assertRaisesRegex(ValueError, "maximum batch"):
            RUNNER.validate_workload({**workload, "distribution": {"type": "uniform"}}, 9, "workload")

    def test_loader_rejects_duplicate_distribution_keys(self):
        import yaml

        config = """bench: {}
iterations:
  test:
    workload:
      distribution:
        type: zipf
        theta: 1
        theta: 2
"""
        with mock.patch.object(RUNNER, "yaml", yaml), self.assertRaisesRegex(ValueError, "duplicate key 'theta'"):
            RUNNER.load_config(config)

    def test_read_key_counts_are_saved(self):
        report = "Benchmark report:\nGet keys: hits=60 misses=3 errors=1\n"
        self.assertEqual(RUNNER.parse_report(report)["read_keys"], {"hits": 60, "misses": 3, "errors": 1})


class TraceReplayConfigTest(unittest.TestCase):
    def setUp(self):
        import yaml

        with mock.patch.object(RUNNER, "yaml", yaml):
            example = Path(__file__).with_name("config.trace.example.yml").read_text(encoding="utf-8")
            self.values = RUNNER.load_config(example)["iterations"]["semianalysis"]

    # Validate the example and pass only replay arguments to the benchmark binary.
    def test_trace_example_builds_command(self):
        iteration = RUNNER.parse_iterations({"trace": self.values})["trace"]
        args = SimpleNamespace(**iteration, perf=False, perf_target="meta")
        command = RUNNER.build_command({"bench": {"binary": "bench"}}, args)
        self.assertEqual(command[command.index("--workload-generator") + 1], "reply-traces")
        self.assertEqual(command[command.index("--traces-file") + 1], self.values["workload"]["traces_file"])
        self.assertFalse({"-t", "-n", "-k", "-w", "-s", "-r", "-b", "--queue-depth"} & set(command))
        options = json.loads(command[command.index("--trace-options") + 1])
        self.assertEqual(options["batch_size"], 128)
        self.assertEqual(options["models"]["claude-opus-4-7"]["kv_bytes_per_token"], 262144)
        self.assertEqual(options["max_active_traces"], 8)
        self.assertEqual(options["warmup_traces"], 0)
        self.assertEqual(options["max_idle_gap_ms"], 5000)
        self.assertEqual(options["shuffle_seed"], 0)
        self.assertNotIn("share_prefixes", options)
        self.assertNotIn("store_decode_output", options)

    # Forward an explicit session count while keeping older trace configs valid and the synthetic flag absent.
    def test_trace_warmup_command(self):
        workload = self.values["workload"]
        workload.pop("warmup_traces")
        for count in (None, 3):
            if count is not None:
                workload["warmup_traces"] = count
            iteration = RUNNER.parse_iterations({"trace": self.values})["trace"]
            args = SimpleNamespace(**iteration, perf=False, perf_target="meta")
            command = RUNNER.build_command({"bench": {"binary": "bench"}}, args)
            self.assertNotIn("-w", command)
            options = json.loads(command[command.index("--trace-options") + 1])
            self.assertEqual(options.get("warmup_traces"), count)

    # Forward both boolean modes to the native client, including false from the 16-client example.
    def test_trace_prefix_sharing(self):
        import yaml

        with mock.patch.object(RUNNER, "yaml", yaml):
            example = Path(__file__).with_name("config.trace.16clients.example.yml").read_text(encoding="utf-8")
            cfg = RUNNER.load_config(example)
        values = cfg["iterations"]["isolated_clients"]
        self.assertEqual(values["processes"], 16)
        self.assertIs(values["workload"]["share_prefixes"], False)
        for shared in (False, True):
            values["workload"]["share_prefixes"] = shared
            iteration = RUNNER.parse_iterations(cfg["iterations"])["isolated_clients"]
            args = SimpleNamespace(**iteration, perf=False, perf_target="meta")
            command = RUNNER.build_command({"bench": cfg["bench"]["candidate"]}, args)
            options = json.loads(command[command.index("--trace-options") + 1])
            self.assertIs(options["share_prefixes"], shared)

    # Reject synthetic workload settings, missing model sizes, and unsupported replay options with field names.
    def test_trace_validation_errors(self):
        workload = self.values["workload"]
        for field in RUNNER.TRACE_FORBIDDEN_FIELDS:
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, f"forbids.*{field}"):
                RUNNER.parse_iterations({"trace": {**self.values, field: 1}})
        for override, field in (
            ({"models": {"model": {"model_type": "GQA"}}}, "kv_bytes_per_token"),
            ({"models": {"model": {"model_type": "MLA", "kv_bytes_per_token": 1}}}, "model_type"),
            ({"batch_size": 0}, "batch_size"),
            ({"batch_size": 8193}, "batch_size"),
            ({"max_active_traces": 0}, "max_active_traces"),
            ({"warmup_traces": -1}, "warmup_traces"),
            ({"warmup_traces": True}, "warmup_traces"),
            ({"warmup_traces": 1.5}, "warmup_traces"),
            ({"warmup_traces": None}, "warmup_traces"),
            ({"max_idle_gap_ms": -1}, "max_idle_gap_ms"),
            ({"shuffle_seed": 1 << 32}, "shuffle_seed"),
            ({"share_prefixes": "false"}, "share_prefixes"),
            ({"share_prefixes": 0}, "share_prefixes"),
            ({"share_prefixes": None}, "share_prefixes"),
            ({"store_decode_output": True}, "store_decode_output"),
        ):
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, field):
                RUNNER.parse_iterations({"trace": {**self.values, "workload": {**workload, **override}}})

    # A full batch can use the entire MMC key limit when each GQA page consumes two keys.
    def test_trace_batch_page_limits(self):
        for pages in (1, 127, 128, 129, 8192):
            with self.subTest(pages=pages):
                workload = {**self.values["workload"], "batch_size": pages}
                iteration = RUNNER.parse_iterations({"trace": {**self.values, "workload": workload}})["trace"]
                self.assertEqual(iteration["workload"]["batch_size"], pages)

    # Accept both an uncapped idle gap and a cap that removes all idle gaps.
    def test_trace_gap_cap_can_be_disabled_or_zero(self):
        workload = self.values["workload"]
        for cap in (None, 0):
            with self.subTest(cap=cap):
                RUNNER.parse_iterations({"trace": {**self.values, "workload": {**workload, "max_idle_gap_ms": cap}}})

    # Keep the per-client warmup count separate from measured bytes, pages, requests and EXISTS statistics.
    def test_trace_report_metrics(self):
        report = (
            "Benchmark report:\n"
            "Client-observed RPC round-trip latency\n"
            "exists 2 3.2 1 4 5 6 1 6\n"
            "exists: success=1 fail=1 transport failures=1 timeouts=0\n"
            "Get pages: hits=4 misses=3 errors=1\n"
            "Written bytes: 12288\n"
            "Replayed model requests: 2\n"
            "Warmup traces per client: 3\n"
            "Trace prefixes shared across clients: false\n"
            "Trace page size: 64 tokens, 2 MMC keys per page\n"
            'Trace page bytes by model: {"small":8192,"large":16777216}\n'
            "Trace batch limit: 128 pages, 256 MMC keys\n"
        )
        result = RUNNER.parse_report(report)
        self.assertEqual(result["exists_transport_failures"], 1)
        self.assertEqual(result["rpc_exists_avg_us"], 3.2)
        self.assertEqual(result["written_bytes"], 12288)
        self.assertEqual(result["replayed_requests"], 2)
        self.assertEqual(result["warmup_traces"], 3)
        self.assertIs(result["share_prefixes"], False)
        self.assertEqual(result["read_pages"], {"hits": 4, "misses": 3, "errors": 1})
        self.assertEqual(result["page_size_tokens"], 64)
        self.assertEqual(result["mmc_keys_per_page"], 2)
        self.assertEqual(result["page_bytes_by_model"], {"small": 8192, "large": 16777216})
        self.assertEqual(result["batch_size_pages"], 128)
        self.assertEqual(result["max_mmc_keys_per_batch"], 256)


BENCHMARK = """
import os
from pathlib import Path
import socket
import sys
import time
control = socket.socket(fileno=int(sys.argv[-1]))
assert not Path('collector-ready').exists()
time.sleep(0.08)
Path('warmup-done').touch()
control.send(('R ' + str(os.getpid())).encode())
if control.recv(1) != b'S':
    sys.exit(3)
assert Path('collector-ready').exists()
Path('workload-started').touch()
print('workload: café', flush=True)
time.sleep(0.03)
if os.environ.get('BENCH_TEST_ABORT'):
    sys.exit(4)
control.send(b'D')
if control.recv(1) != b'T':
    sys.exit(5)
assert Path('collector-stopped').exists()
print('teardown', flush=True)
control.close()
"""
COLLECTOR = """
from pathlib import Path
import signal
import sys
import time
assert Path('warmup-done').exists()
assert '-p' in sys.argv
assert sys.argv[sys.argv.index('-p') + 1].isdigit()
def finish(signum, frame):
    print('net_pool0;handle_request 15000')
    print('AccWrk:0;epoll_wait 1000')
    Path('collector-stopped').touch()
    sys.exit(0)
signal.signal(signal.SIGINT, finish)
Path('collector-ready').touch()
while True:
    time.sleep(0.01)
"""


class SchedulingTest(unittest.TestCase):
    # Pause once between consecutive launches, including build, workload and rerun changes after failed runs.
    def test_main_runs_repeats_before_iterations_and_builds(self):
        targets = {"baseline": {}, "candidate": {}}
        iterations = {"read-heavy": {}, "mixed": {}}
        cfg = {"tag": "matrix-run", "bench": targets, "iterations": iterations, "grafana": {"enabled": True}}
        exit_codes = [0, 3, 0, 0, 0, 0, 5, 0]
        launches = []
        clock = mock.Mock()
        clock.monotonic.return_value = 0

        def advance(seconds):
            clock.monotonic.return_value += seconds

        def launch(*_args):
            launches.append(clock.monotonic())
            return exit_codes[len(launches) - 1]

        clock.sleep.side_effect = advance
        with (
            contextlib.redirect_stdout(io.StringIO()) as stdout,
            mock.patch.object(sys, "argv", ["runner.py", "--config", __file__]),
            mock.patch.object(RUNNER, "load_config", return_value=cfg),
            mock.patch.object(RUNNER, "parse_targets", return_value=(targets, 2)),
            mock.patch.object(RUNNER, "parse_iterations", return_value=iterations),
            mock.patch.object(RUNNER, "time", clock),
            mock.patch.object(RUNNER, "grafana_request") as grafana,
            mock.patch.object(RUNNER, "run_workload", side_effect=launch) as run_workload,
        ):
            with self.assertRaises(SystemExit) as exit_status:
                RUNNER.main()
        self.assertEqual(exit_status.exception.code, 3)
        self.assertEqual(launches, [60 * i for i in range(len(exit_codes))])
        self.assertEqual(clock.monotonic(), launches[-1])
        grafana.assert_not_called()
        previews = [line for line in stdout.getvalue().splitlines() if line.startswith("Next benchmark")]
        self.assertEqual(previews, [
            f"Next benchmark in 60s | memcache: {target} | workload: {workload} | {run}/{total}"
            for target, workload, run, total in (call.args[3:] for call in run_workload.call_args_list[1:])
        ])
        self.assertEqual([call.args[0]["tag"] for call in run_workload.call_args_list], [cfg["tag"]] * len(exit_codes))
        self.assertEqual([call.args[3:] for call in run_workload.call_args_list], [
            ("baseline", "read-heavy", 1, 2),
            ("candidate", "read-heavy", 1, 2),
            ("baseline", "mixed", 1, 2),
            ("candidate", "mixed", 1, 2),
            ("baseline", "read-heavy", 2, 2),
            ("candidate", "read-heavy", 2, 2),
            ("baseline", "mixed", 2, 2),
            ("candidate", "mixed", 2, 2),
        ])
        self.assertEqual([line.strip("= ") for line in stdout.getvalue().splitlines() if line.startswith("=")], [
            "Begin rerun 1/2",
            "memcache: baseline | workload: read-heavy | 1/2",
            "memcache: candidate | workload: read-heavy | 1/2",
            "memcache: baseline | workload: mixed | 1/2",
            "memcache: candidate | workload: mixed | 1/2",
            "End rerun 1/2",
            "Begin rerun 2/2",
            "memcache: baseline | workload: read-heavy | 2/2",
            "memcache: candidate | workload: read-heavy | 2/2",
            "memcache: baseline | workload: mixed | 2/2",
            "memcache: candidate | workload: mixed | 2/2",
            "End rerun 2/2",
        ])

    # Refresh the terminal each second while the stdout log gets a single preview without carriage returns.
    def test_interactive_countdown_with_log(self):
        terminal = io.StringIO()
        terminal.isatty = lambda: True
        log = io.StringIO()
        with (
            contextlib.redirect_stdout(RUNNER.StdoutTee(terminal, log)),
            mock.patch.object(RUNNER, "time") as clock,
        ):
            clock.monotonic.side_effect = [0, *range(60)]
            RUNNER.pause_before_benchmark("next run")
        self.assertEqual(log.getvalue().strip(), "Next benchmark in 60s | next run")
        ticks = terminal.getvalue().rstrip().split("\r")[1:]
        self.assertEqual(ticks, [f"Starting in {i:2d}s" for i in range(60, 0, -1)])
        self.assertEqual(clock.sleep.call_args_list, [mock.call(1)] * 60)

    # Save the live benchmark output and markers to a new file when the start timestamp collides.
    def test_stdout_log_matches_terminal_and_preserves_existing_file(self):
        started_at = RUNNER.datetime(2026, 12, 1, 14, 30, 5, 123456, tzinfo=RUNNER.timezone.utc)
        targets = {"baseline": {}}
        iterations = {"legacy": {}}

        def run_workload(*_args):
            command = [sys.executable, "-c", "print('Benchmark report: café')"]
            return RUNNER.run(command, None)[0]

        with tempfile.TemporaryDirectory() as tmp:
            log_base = Path(tmp) / "bench.log"
            existing = log_base.with_name("bench-2026-12-01_14-30-05.123456Z.log")
            existing.write_text("previous results\n", encoding="utf-8")
            cfg = {"bench": targets, "iterations": iterations, "stdout_file": str(log_base)}
            with (
                contextlib.redirect_stdout(io.StringIO()) as stdout,
                mock.patch.object(sys, "argv", ["runner.py", "--config", __file__]),
                mock.patch.object(RUNNER, "datetime") as clock,
                mock.patch.object(RUNNER, "load_config", return_value=cfg),
                mock.patch.object(RUNNER, "parse_targets", return_value=(targets, 1)),
                mock.patch.object(RUNNER, "parse_iterations", return_value=iterations),
                mock.patch.object(RUNNER, "run_workload", side_effect=run_workload),
            ):
                clock.now.return_value = started_at
                with self.assertRaises(SystemExit) as exit_status:
                    RUNNER.main()
                self.assertIs(sys.stdout, stdout)

            self.assertEqual(exit_status.exception.code, 0)
            self.assertEqual(existing.read_text(encoding="utf-8"), "previous results\n")
            log = log_base.with_name("bench-2026-12-01_14-30-05.123456Z-2.log")
            self.assertEqual(log.read_text(encoding="utf-8"), stdout.getvalue())
            self.assertIn("Benchmark report: café\n", stdout.getvalue())


class LatencyReportTest(unittest.TestCase):
    # Close startup at the ready barrier and post the separate measured region only after the benchmark exits.
    def test_multiline_grafana_annotation_preserves_full_command(self):
        binary = "/workspace/candidate & debug/build/bench_meta_service"
        cfg = {
            "bench": {"cwd": "/workspace/candidate & debug", "binary": binary},
            "grafana": {"enabled": True, "tags": ["test"], "dashboard_uid": "bench", "panel_id": 4},
        }
        git_commit = "0123456789abcdef" * 2 + "01234567"
        output = (
            "Benchmark report: maximum logical concurrency=2\n"
            "Workload window (Unix ms): start=1700000000123 end=1700000000789\n"
            "Benchmark finished.\n"
        )

        def run(*args, **_kwargs):
            request.assert_called_once()
            on_profile = args[2]
            on_profile(b"R 123")
            self.assertEqual(request.call_count, 2)
            self.assertEqual(request.call_args.args[1:3], ("PATCH", "/api/annotations/42"))
            on_profile(b"D")
            self.assertEqual(request.call_count, 2)
            return 0, output

        with (
            mock.patch.object(RUNNER, "build_command", return_value=[binary, "-p", "2"]),
            mock.patch.object(RUNNER, "read_git_commit", return_value=(git_commit, "Optimize <lookup>")),
            mock.patch.object(RUNNER, "run", side_effect=run),
            mock.patch.object(RUNNER.time, "time_ns", side_effect=[1699999970000000000, 1700000000100000000]),
            mock.patch.object(RUNNER, "grafana_request", side_effect=[{"id": 42}, {}, {"id": 43}]) as request,
            contextlib.redirect_stdout(io.StringIO()),
        ):
            self.assertEqual(RUNNER.run_workload(cfg, SimpleNamespace(), None, "candidate", "read-heavy", 2, 3), 0)

        startup, close, create = (call.args for call in request.call_args_list)
        self.assertEqual(startup[1:3], ("POST", "/api/annotations"))
        self.assertEqual(startup[3], {
            **create[3], "time": 1699999970000, "timeEnd": 1699999970000, "text": "Startup<br>\n" + create[3]["text"],
        })
        self.assertEqual(close[1:], ("PATCH", "/api/annotations/42", {"timeEnd": 1700000000100}))
        self.assertEqual(create[1:3], ("POST", "/api/annotations"))
        self.assertEqual(create[3]["time"], 1700000000123)
        self.assertEqual(create[3]["timeEnd"], 1700000000789)
        self.assertEqual(create[3]["dashboardUID"], "bench")
        self.assertEqual(create[3]["panelId"], 4)
        self.assertEqual(create[3]["tags"], ["test"])
        self.assertEqual(create[3]["text"].split("<br>\n"), [
            "bench: candidate",
            "workload: read-heavy",
            "run: 2/3",
            f"commit: {git_commit}",
            "Optimize &lt;lookup&gt;",
            "cmd: '/workspace/candidate &amp; debug/build/bench_meta_service' -p 2",
        ])

    # If the benchmark exits during setup, close startup once and skip the missing workload.
    def test_grafana_failed_startup(self):
        cfg = {"bench": {"cwd": "."}, "grafana": {"enabled": True}}
        with (
            mock.patch.object(RUNNER, "build_command", return_value=["bench"]),
            mock.patch.object(RUNNER, "read_git_commit", return_value=(None, None)),
            mock.patch.object(RUNNER, "run", return_value=(1, "Benchmark failed.")),
            mock.patch.object(RUNNER, "grafana_request", side_effect=[{"id": 42}, {}]) as request,
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()),
        ):
            self.assertEqual(RUNNER.run_workload(cfg, SimpleNamespace(), None, "test", "mixed", 1, 1), 1)
        self.assertEqual(request.call_count, 2)
        self.assertEqual(request.call_args.args[1:3], ("PATCH", "/api/annotations/42"))

    # A missing curl executable during startup closure must still allow the workload to start and drain.
    def test_grafana_unavailable_at_start_barrier(self):
        cfg = {"grafana": {"enabled": True, "url": "http://localhost"}}
        profile = RUNNER.WorkloadProfile(cfg, "perf.data", startup_annotation_id=42)
        with (
            mock.patch.object(RUNNER.subprocess, "run", side_effect=FileNotFoundError("curl")) as curl,
            contextlib.redirect_stderr(io.StringIO()) as errors,
        ):
            profile.on_event(b"R 123")
            profile.on_event(b"D")
            profile.close()
        curl.assert_called_once()
        self.assertIn("--max-time", curl.call_args.args[0])
        self.assertIn("Grafana call failed", errors.getvalue())
        self.assertIsNotNone(profile.duration_s)

    # Older binaries use both profile barriers to exclude startup and teardown from the annotation.
    def test_grafana_uses_barriers_for_older_binary(self):
        cfg = {"grafana": {"enabled": True}}
        profile = SimpleNamespace(started_at=RUNNER.datetime.fromtimestamp(100.125, RUNNER.timezone.utc),
                                  duration_s=1.5)
        with (
            mock.patch.object(RUNNER, "grafana_request", return_value={"id": 42}) as request,
            contextlib.redirect_stdout(io.StringIO()) as stdout,
        ):
            RUNNER.grafana_workload_annotation(cfg, "test", "Benchmark finished.", profile)
        self.assertIn("approximate", stdout.getvalue())
        self.assertEqual(request.call_args.args[3]["time"], 100125)
        self.assertEqual(request.call_args.args[3]["timeEnd"], 101625)

    # Missing or reversed bounds must never produce a fabricated annotation covering the entire process.
    def test_grafana_skips_incomplete_or_invalid_window(self):
        cfg = {"grafana": {"enabled": True}}
        profile = SimpleNamespace(started_at=RUNNER.datetime.now(RUNNER.timezone.utc), duration_s=None)
        with mock.patch.object(RUNNER, "grafana_request") as request, contextlib.redirect_stderr(io.StringIO()):
            RUNNER.grafana_workload_annotation(cfg, "test", "Benchmark failed.", profile)
            RUNNER.grafana_workload_annotation(cfg, "test", "Workload window (Unix ms): start=2 end=1", profile)
        request.assert_not_called()

    # The runner must add both names to the live and saved output even if the header spans two writes.
    def test_configuration_names_in_streamed_output(self):
        command = [
            sys.executable, "-c",
            "import time; print('Config', end='', flush=True); time.sleep(0.05); "
            "print('uration:\\n  Build mode: DEBUG')",
        ]
        fields = "  Bench name:      candidate\n  Iteration name:  read-heavy\n"
        with contextlib.redirect_stdout(io.StringIO()) as stdout:
            exit_code, output = RUNNER.run(command, None, configuration=fields)
        self.assertEqual(exit_code, 0)
        self.assertEqual(output, f"Configuration:\n{fields}  Build mode: DEBUG\n")
        self.assertEqual(stdout.getvalue(), output)

    # Both pool columns must reach MongoDB with numeric values, sample counts, and nulls for unavailable metrics.
    def test_transposed_net_worker_stats_in_mongo_document(self):
        cfg = {"bench": {"cwd": "."}, "mongo": {"database": "memcache", "collection": "bench_meta_service"}}
        output = """Benchmark report: maximum logical concurrency=2
MetaService network worker statistics (across workers)
Metric (avg / stddev)     net_pool (MemCache workers)      AccWrk (transport layer)
Worker count                                   1,600                            4
CPU                                 52.00% / 4.50 pp              32.00% / 6.00 pp
User CPU                            43.25% / 4.00 pp              22.00% / 4.00 pp
Kernel CPU                           8.75% / 0.50 pp              10.00% / 2.00 pp
Runnable wait               2.00% / 1.00 pp (n=1,200)                         N/A
Estimated sleep            46.00% / 5.50 pp (n=1,200)                         N/A
Voluntary switches             12,345.75 / 12,000.50                324.00 / 6.00
Involuntary switches                  123.00 / 25.00                  10.00 / 2.00

MetaService RSS change: -12.50 MiB
Benchmark finished.
"""
        client = mock.MagicMock()
        with (
            mock.patch.object(RUNNER, "build_command", return_value=["bench_meta_service"]),
            mock.patch.object(RUNNER, "run", return_value=(0, output)),
            contextlib.redirect_stdout(io.StringIO()),
        ):
            self.assertEqual(RUNNER.run_workload(cfg, SimpleNamespace(), client, "local", "mixed", 2, 3), 0)

        insert = client["memcache"]["bench_meta_service"].insert_one
        insert.assert_called_once()
        self.assertNotIn("tag", insert.call_args.args[0])
        self.assertEqual(insert.call_args.args[0]["run"], 2)
        self.assertEqual(insert.call_args.args[0]["rerun"], 3)
        self.assertEqual(insert.call_args.args[0]["meta_rss_delta"], {"value": -12.5, "unit": "MiB"})
        stats = insert.call_args.args[0]["meta_net_worker_stats"]
        self.assertEqual(stats, {
            "net_pool": {
                "cpu_pct": {"workers": 1600, "avg": 52.0, "stddev": 4.5},
                "user_cpu_pct": {"workers": 1600, "avg": 43.25, "stddev": 4.0},
                "kernel_cpu_pct": {"workers": 1600, "avg": 8.75, "stddev": 0.5},
                "runnable_wait_pct": {"workers": 1200, "avg": 2.0, "stddev": 1.0},
                "sleep_estimate_pct": {"workers": 1200, "avg": 46.0, "stddev": 5.5},
                "voluntary_switches": {"workers": 1600, "avg": 12345.75, "stddev": 12000.5},
                "involuntary_switches": {"workers": 1600, "avg": 123.0, "stddev": 25.0},
            },
            "AccWrk": {
                "cpu_pct": {"workers": 4, "avg": 32.0, "stddev": 6.0},
                "user_cpu_pct": {"workers": 4, "avg": 22.0, "stddev": 4.0},
                "kernel_cpu_pct": {"workers": 4, "avg": 10.0, "stddev": 2.0},
                "runnable_wait_pct": {"workers": 0, "avg": None, "stddev": None},
                "sleep_estimate_pct": {"workers": 0, "avg": None, "stddev": None},
                "voluntary_switches": {"workers": 4, "avg": 324.0, "stddev": 6.0},
                "involuntary_switches": {"workers": 4, "avg": 10.0, "stddev": 2.0},
            },
        })

    # Signed increases, zero, and unavailable RSS changes must retain their values and units.
    def test_meta_service_rss_delta(self):
        for text, expected in (
            ("+1.25 GiB", {"value": 1.25, "unit": "GiB"}),
            ("0 KiB", {"value": 0, "unit": "KiB"}),
            ("N/A", None),
        ):
            with self.subTest(text=text):
                results = RUNNER.parse_report(f"Benchmark report:\nMetaService RSS change: {text}\nBenchmark finished.")
                self.assertEqual(results["meta_rss_delta"], expected)

    # The tag must come first in MongoDB alongside startup settings and Git metadata from the target cwd.
    def test_meta_service_settings_in_mongo_document(self):
        cwd = "/workspace/target-checkout"
        git_commit = "0123456789abcdef" * 2 + "01234567"
        git_commit_title = "Optimize metadata lookups"
        git_output = SimpleNamespace(stdout=f"{git_commit}\n{git_commit_title}\n")
        cfg = {
            "tag": "lru-comparison",
            "bench": {"cwd": cwd},
            "mongo": {"database": "memcache", "collection": "bench_meta_service"},
        }
        for build_mode, lru_type, shards, expected_count in (
            ("DEBUG", "lru", "N/A", None),
            ("RELEASE", "sharded_lru", "32", 32),
            ("PROFILING", "sharded_lru", "32", 32),
        ):
            with self.subTest(build_mode=build_mode, lru_type=lru_type):
                output = f"""Configuration:
  Build mode:   {build_mode}
  Processes:    2
  MetaService LRU type:    {lru_type}
  LRU shards:              {shards}
  Async network workers:   16
  TCP transport workers:   4

Benchmark report: maximum logical concurrency=2
Client-observed RPC round-trip latency (us = microseconds)
put-alloc 2 5.50 5.00 6.00 6.00 6.00 5.00 6.00
get-finish 1 4.00 4.00 4.00 4.00 4.00 4.00 4.00
get-finish: success=1 fail=1 transport failures=0 timeouts=1
Benchmark finished.
"""
                client = mock.MagicMock()
                with (
                    mock.patch.object(RUNNER, "build_command", return_value=["bench_meta_service"]),
                    mock.patch.object(RUNNER, "run", return_value=(0, output)) as run,
                    mock.patch.object(RUNNER.subprocess, "run", return_value=git_output) as git,
                    contextlib.redirect_stdout(io.StringIO()),
                ):
                    self.assertEqual(RUNNER.run_workload(cfg, SimpleNamespace(), client, "local", "mixed", 1, 1), 0)
                self.assertEqual(git.call_args.args[0][-2:], ["--format=%H%n%s", "HEAD"])
                self.assertEqual(git.call_args.kwargs["cwd"], cwd)
                self.assertEqual(
                    run.call_args.kwargs["configuration"],
                    f"  Bench name:        local\n  Iteration name:    mixed\n"
                    f"  Git commit:        {git_commit}\n  Git commit title:  {git_commit_title}\n",
                )
                insert = client["memcache"]["bench_meta_service"].insert_one
                self.assertEqual(next(iter(insert.call_args.args[0].items())), ("tag", "lru-comparison"))
                insert.assert_called_once()
                doc = insert.call_args.args[0]
                self.assertEqual(doc["bench_name"], "local")
                self.assertEqual(doc["iteration_name"], "mixed")
                self.assertEqual(doc["git_commit"], git_commit)
                self.assertEqual(doc["git_commit_title"], git_commit_title)
                self.assertEqual(doc["build_mode"], build_mode)
                self.assertEqual(doc["meta_lru_type"], lru_type)
                self.assertEqual(doc["meta_lru_shard_count"], expected_count)
                self.assertEqual(doc["meta_net_async_workers"], 16)
                self.assertEqual(doc["meta_net_tcp_workers"], 4)
                self.assertEqual(doc["rpc_put_alloc_p99_us"], 6.0)
                self.assertEqual(doc["rpc_get_finish_samples"], 1)
                self.assertEqual(doc["get_finish_timeouts"], 1)
                self.assertEqual(doc["output"], output)

    # A run that stops after configuration still yields the available settings and a failed completion marker.
    def test_meta_service_settings_without_final_report(self):
        output = """Configuration:
  LRU shards:              32
Benchmark failed.
"""
        results = RUNNER.parse_report(output)
        self.assertEqual(results["meta_lru_shard_count"], 32)
        self.assertFalse(results["finished"])

    # Separate client distributions must retain their counts and percentiles without overwriting or averaging.
    def test_per_process_percentiles(self):
        output = """Benchmark report: queue depth/thread=1, completion mode=poll, maximum logical concurrency=2
Client process: rank=1, pid=101
Client-observed RPC round-trip latency (us = microseconds)
get 2500 70.25 65.25 90.25 120.25 125.25 60.25 130.25
Submission duration (us = microseconds; overlaps RPC latency)
get 2501 5.25 4.25 6.25 8.25 9.25 1.25 10.25
Client process: rank=2, pid=102
Client-observed RPC round-trip latency (us = microseconds)
get 100 80.25 75.25 95.25 125.25 130.25 65.25 130.25
Submission duration (us = microseconds; overlaps RPC latency)
get 101 6.25 5.25 7.25 9.25 10.25 2.25 11.25
Logical Put: success=0 fail=0
get: success=2600 fail=0 transport failures=0 timeouts=0
Total logical ops: 2600, achieved logical ops/sec: 1300.00
Benchmark finished.
"""
        results = RUNNER.parse_report(output)
        first, second = results["per_process"]
        self.assertEqual((first["rank"], first["pid"]), (1, 101))
        self.assertEqual(first["rpc_get_samples"], 2500)
        self.assertEqual(first["sub_get_samples"], 2501)
        self.assertEqual(first["rpc_get_p99_us"], 120.25)
        self.assertEqual(second["rpc_get_p99_us"], 125.25)
        self.assertEqual(second["sub_get_p999_us"], 10.25)
        self.assertNotIn("rpc_get_p99_us", results)
        self.assertEqual(results["get_success"], 2600)
        self.assertTrue(results["finished"])

    # Older aggregate reports must retain top-level latency and settings printed in the final report.
    def test_legacy_aggregate_async_report(self):
        output = """Benchmark report:
MetaService: LRU=lru, LRU shards=N/A, async network workers=16, TCP transport workers=4
Client-observed RPC round-trip latency
get 100 70 64 128 128 256 10 200
Submission duration
get 100 5 4 8 8 16 1 12
"""
        results = RUNNER.parse_report(output)
        self.assertEqual(results["rpc_get_p99_us"], 128)
        self.assertEqual(results["sub_get_samples"], 100)
        self.assertIsNone(results["meta_lru_shard_count"])
        self.assertEqual(results["meta_net_tcp_workers"], 4)
        self.assertNotIn("per_process", results)


class ProfilingTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        previous_directory = os.getcwd()
        os.chdir(self.root)
        self.addCleanup(os.chdir, previous_directory)
        # The fake tool runs in the runner's directory, just like the real BCC tool.
        collector = self.root / "offcpu-tool"
        collector.write_text(f"#!{sys.executable}\n{COLLECTOR}", encoding="utf-8")
        collector.chmod(0o700)
        self.collector = collector
        self.cfg = {"offcpu": {"enabled": True, "tool": str(collector), "startup_wait_seconds": 0.15}}
        self.profile = RUNNER.WorkloadProfile(self.cfg, str(self.root / "perf.data"))
        self.addCleanup(self.profile.close)

    def run_benchmark(self, benchmark=BENCHMARK):
        # Keep cwd changes local to these sequential tests; no external services are contacted.
        with contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            return RUNNER.run([sys.executable, "-c", benchmark], str(self.root), self.profile.on_event)

    def test_collection_is_between_warmup_and_teardown(self):
        start = time.monotonic()
        exit_code, output = self.run_benchmark()
        elapsed = time.monotonic() - start
        self.assertEqual(exit_code, 0, output)
        self.assertIn("workload: café", output)
        self.assertIn("teardown", output)
        self.assertIsNotNone(self.profile.started_at)
        self.assertGreater(self.profile.duration_s, 0)
        self.assertLess(self.profile.duration_s, elapsed - 0.15)
        self.assertTrue(self.profile.offcpu["stopped"])
        self.assertTrue(self.profile.offcpu["valid"])
        self.assertIsNotNone(self.profile.offcpu["process"].poll())
        self.assertTrue(self.profile.offcpu["file"].closed)
        with mock.patch.object(RUNNER, "upload_folded", return_value=True) as upload:
            RUNNER.finish_offcpu(self.cfg, SimpleNamespace(pyroscope_name="test"), self.profile.offcpu,
                                 self.profile.started_at, self.profile.duration_s)
        self.assertEqual(upload.call_args.args[-2:], (self.profile.started_at, self.profile.duration_s))
        self.assertIn("net_pool0;", Path(self.profile.offcpu["path"]).read_text(encoding="utf-8"))
        self.assertIn("AccWrk:0;", Path(self.profile.offcpu["path"]).read_text(encoding="utf-8"))

    def test_startup_failure_does_not_release_workload(self):
        self.collector.write_text(f"#!{sys.executable}\nraise SystemExit(2)\n", encoding="utf-8")
        exit_code, output = self.run_benchmark()
        self.assertEqual(exit_code, 3, output)
        self.assertFalse((self.root / "workload-started").exists())
        self.assertIsNone(self.profile.started_at)

    def test_aborted_benchmark_still_reaps_collector(self):
        with mock.patch.dict("os.environ", {"BENCH_TEST_ABORT": "1"}):
            exit_code, output = self.run_benchmark()
        self.assertEqual(exit_code, 4, output)
        self.assertIsNone(self.profile.duration_s)
        self.profile.close()
        self.profile.close()
        self.assertTrue((self.root / "collector-stopped").exists())
        self.assertIsNotNone(self.profile.offcpu["process"].poll())

    def test_protocol_rejects_out_of_order_messages(self):
        with self.assertRaises(RuntimeError):
            self.profile.on_event(b"D")
        with self.assertRaises(ValueError):
            self.profile.on_event(b"R invalid-pid")

    def test_collector_exit_during_workload_rejects_profile(self):
        self.collector.write_text(
            f"#!{sys.executable}\nfrom pathlib import Path\nimport time\n"
            "Path('collector-ready').touch()\ntime.sleep(0.25)\n", encoding="utf-8")
        exit_code, output = self.run_benchmark(BENCHMARK.replace("time.sleep(0.03)", "time.sleep(0.4)"))
        self.assertEqual(exit_code, 5, output)
        self.assertFalse(self.profile.offcpu["valid"])
        self.assertTrue(self.profile.offcpu["stopped"])

    def test_disabled_offcpu_still_tracks_workload_window(self):
        self.cfg["offcpu"]["enabled"] = False
        self.profile.on_event(b"R 123")
        self.profile.on_event(b"D")
        self.assertIsNone(self.profile.offcpu)
        self.assertIsNotNone(self.profile.duration_s)

    def test_offcpu_only_run_forwards_selected_target(self):
        values = {name: default for name, _, _, default, _ in RUNNER.PARAMS}
        values.update(perf=False, perf_freq=99, perf_target="clients", meta_numa=None, worker_numa=None,
                      completion_mode="poll", numa_mem="none")
        command = RUNNER.build_command({"bench": {"binary": "bench"}}, SimpleNamespace(**values))
        self.assertNotIn("--perf", command)
        self.assertEqual(command[command.index("--perf-target") + 1], "clients")

    def test_plain_run_preserves_exit_code_and_output(self):
        with contextlib.redirect_stdout(io.StringIO()):
            exit_code, output = RUNNER.run([sys.executable, "-c", "print('hello'); raise SystemExit(7)"], None)
        self.assertEqual(exit_code, 7)
        self.assertEqual(output, "hello\n")

    def test_collector_descendants_are_reaped(self):
        children = """
import os
import signal
from pathlib import Path
import time
live = os.fork()
if live == 0:
    signal.signal(signal.SIGINT, signal.SIG_DFL)
    while True:
        time.sleep(1)
zombie = os.fork()
if zombie == 0:
    os._exit(0)
Path('collector-children').write_text(f'{live} {zombie}')
"""
        self.collector.write_text(f"#!{sys.executable}\n{children}\n{COLLECTOR}", encoding="utf-8")
        exit_code, output = self.run_benchmark()
        self.assertEqual(exit_code, 0, output)
        for pid in (self.root / "collector-children").read_text().split():
            self.assertFalse(Path(f"/proc/{pid}").exists(), f"collector child {pid} was not reaped")


class ProcessCleanupTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def assert_reaped(self):
        pids = (self.root / "pids").read_text().split()
        self.assertEqual(len(pids), 3)
        for pid in pids:
            self.assertFalse(Path(f"/proc/{pid}").exists(), f"process {pid} still exists (including zombies)")

    def benchmark(self, wait_for_control=False):
        return """
import os
from pathlib import Path
import signal
import socket
import sys
import time
live = os.fork()
if live == 0:
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    Path('child-ready').touch()
    while True:
        time.sleep(1)
zombie = os.fork()
if zombie == 0:
    os._exit(0)
while not Path('child-ready').exists():
    time.sleep(0.01)
Path('pids').write_text(f'{os.getpid()} {live} {zombie}')
time.sleep(0.05)
""" + ("""
control = socket.socket(fileno=int(sys.argv[-1]))
control.send(('R ' + str(os.getpid())).encode())
control.recv(1)
time.sleep(60)
""" if wait_for_control else "os._exit(7)\n")

    def test_crashed_coordinator_reaps_orphans_and_escalates_shutdown(self):
        with mock.patch.object(RUNNER, "PROCESS_STOP_TIMEOUT_SECONDS", 0.15), \
                contextlib.redirect_stdout(io.StringIO()):
            exit_code, _ = RUNNER.run([sys.executable, "-c", self.benchmark()], str(self.root))
        self.assertEqual(exit_code, 7)
        self.assert_reaped()

    def test_sigterm_reaps_coordinator_and_descendants(self):
        previous = signal.getsignal(signal.SIGTERM)

        def interrupt(_):
            os.kill(os.getpid(), signal.SIGTERM)

        with mock.patch.object(RUNNER, "PROCESS_STOP_TIMEOUT_SECONDS", 0.15), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(KeyboardInterrupt):
                RUNNER.run([sys.executable, "-c", self.benchmark(wait_for_control=True)],
                           str(self.root), interrupt)
        self.assertEqual(signal.getsignal(signal.SIGTERM), previous)
        self.assert_reaped()

    def test_ctrl_c_reaps_coordinator_and_descendants(self):
        def interrupt(_):
            raise KeyboardInterrupt

        with mock.patch.object(RUNNER, "PROCESS_STOP_TIMEOUT_SECONDS", 0.15), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(KeyboardInterrupt):
                RUNNER.run([sys.executable, "-c", self.benchmark(wait_for_control=True)],
                           str(self.root), interrupt)
        self.assert_reaped()


if __name__ == "__main__":
    unittest.main()
