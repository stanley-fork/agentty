#!/usr/bin/env python3
"""Offline check of the Harbor xibe agent, no Docker and no API spend.

Drives the real Xibe class (install -> run -> ATIF) through a stand-in for
Harbor's environment that runs commands on this machine, against
tests/acp/fake_openai_server.py, with a local xibe binary.

    python -m venv /tmp/hb && /tmp/hb/bin/pip install harbor
    /tmp/hb/bin/python scripts/harbor/test_xibe_agent.py build/xibe
"""

from __future__ import annotations

import asyncio
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path, PurePosixPath

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))

from harbor.environments.base import ExecResult  # noqa: E402
from harbor.models.agent.context import AgentContext  # noqa: E402

import xibe_agent  # noqa: E402

failures = 0


def check(cond: bool, what: str) -> None:
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1


class LocalEnv:
    """The slice of harbor's BaseEnvironment an installed agent touches."""

    default_user = None

    def __init__(self, workdir: Path, home: Path):
        self.workdir, self.home = workdir, home
        self.commands: list[str] = []

    async def exec(self, command, user=None, env=None, cwd=None, timeout_sec=None):
        self.commands.append(command)
        full = {"PATH": os.environ["PATH"], "HOME": str(self.home), **(env or {})}
        p = await asyncio.create_subprocess_exec(
            "sh", "-c", command, cwd=cwd or self.workdir, env=full,
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        out, err = await asyncio.wait_for(p.communicate(), timeout=timeout_sec or 120)
        return ExecResult(stdout=out.decode(), stderr=err.decode(), return_code=p.returncode)

    async def upload_file(self, source_path, target_path):
        Path(target_path).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(source_path, target_path)


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


SAMPLE = "\n".join(json.dumps(e) for e in [
    {"type": "system", "subtype": "init", "session_id": "s1", "tools": ["shell"]},
    {"type": "assistant", "session_id": "s1", "message": {
        "model": "m1", "content": [
            {"type": "thinking", "thinking": "look first"},
            {"type": "tool_use", "id": "c0", "name": "shell", "input": {"command": "ls"}}],
        "usage": {"input_tokens": 100, "cache_read_input_tokens": 900,
                  "cache_creation_input_tokens": 0, "output_tokens": 7}}},
    {"type": "user", "session_id": "s1", "message": {"role": "user", "content": [
        {"type": "tool_result", "tool_use_id": "c0", "content": "a.txt", "is_error": False}]}},
    {"type": "assistant", "session_id": "s1", "message": {
        "model": "m1", "content": [{"type": "text", "text": "done"}],
        "usage": {"input_tokens": 20, "cache_read_input_tokens": 1000, "output_tokens": 3}}},
    {"type": "result", "subtype": "success", "is_error": False, "num_turns": 2,
     "session_id": "s1", "duration_ms": 12,
     "usage": {"input_tokens": 120, "cache_read_input_tokens": 1900,
               "cache_creation_input_tokens": 0, "output_tokens": 10}},
]) + "\nnot json\n"


def test_converter() -> None:
    t = xibe_agent.stream_json_to_atif(SAMPLE, version="9", model="x/m1", instruction="do it")
    check(t is not None, "converter: builds a trajectory")
    check([s.source for s in t.steps] == ["user", "agent", "agent"], "converter: user + 2 agent steps")
    a = t.steps[1]
    check(a.tool_calls and a.tool_calls[0].function_name == "shell"
          and a.tool_calls[0].arguments == {"command": "ls"}, "converter: tool call kept")
    check(a.reasoning_content == "look first", "converter: thinking kept as reasoning")
    check(a.observation and a.observation.results[0].content == "a.txt"
          and a.observation.results[0].source_call_id == "c0", "converter: tool result attached to its call")
    check(a.metrics.prompt_tokens == 1000 and a.metrics.cached_tokens == 900,
          "converter: step prompt tokens count the cache")
    fm = t.final_metrics
    check((fm.total_prompt_tokens, fm.total_cached_tokens, fm.total_completion_tokens) == (2020, 1900, 10),
          "converter: totals from the result line")
    check(fm.extra.get("num_turns") == 2 and t.session_id == "s1", "converter: session and turns")
    check(xibe_agent.stream_json_to_atif("", version="9", model=None) is None, "converter: empty -> None")


async def test_end_to_end(binary: Path) -> None:
    port = free_port()
    tmp = Path(tempfile.mkdtemp(prefix="xibe-harbor-"))
    work, home, logs, inst = tmp / "app", tmp / "home", tmp / "logs" / "agent", tmp / "inst"
    for d in (work, home, logs, inst):
        d.mkdir(parents=True)
    server = subprocess.Popen(
        [sys.executable, str(ROOT / "tests/acp/fake_openai_server.py"), str(port)],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        start_new_session=True,
    )
    try:
        deadline = time.monotonic() + 10
        while True:
            try:
                urllib.request.urlopen(f"http://127.0.0.1:{port}/v1/models", timeout=1)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.05)

        agent = xibe_agent.Xibe(
            logs_dir=logs,
            model_name="openai/fake-small",
            environment_logs_dir=PurePosixPath(str(logs)),
            binary=str(binary),
            base_url=f"http://127.0.0.1:{port}/v1",
            extra_env={"OPENAI_API_KEY": "sk-test", "XIBE_NO_PREWARM": "1",
                       "XIBE_THREADS_DIR": str(tmp / "threads")},
        )
        agent.install_dir = PurePosixPath(str(inst))
        env = LocalEnv(work, home)
        await agent.install(env)
        check((inst / "xibe").is_file(), "install: binary uploaded")

        task = "please write the file out.txt (secret-word-7)"
        ctx = AgentContext()
        await agent.run(task, env, ctx)
        run_cmd = env.commands[-1]
        check("secret-word-7" not in run_cmd, "run: instruction is not in the command line")
        check("--sandbox off" in run_cmd and "--effort high" in run_cmd
              and "--max-turns 500" in run_cmd, "run: benchmark flags passed")
        check((work / "out.txt").is_file(), "run: xibe's write tool made out.txt in the task dir")
        check((logs / "xibe.exit").read_text().strip() == "0", "run: exit code recorded")

        agent.populate_context_post_run(ctx)
        traj = json.loads((logs / "trajectory.json").read_text())
        calls = [c["function_name"] for s in traj["steps"] for c in (s.get("tool_calls") or [])]
        check("write" in calls, f"atif: the write call is in the trajectory ({calls})")
        check(traj["steps"][0]["source"] == "user" and "secret-word-7" in traj["steps"][0]["message"],
              "atif: the task is the first step")
        check(ctx.n_input_tokens > 0 and ctx.n_output_tokens >= 0, "context: token counts filled")
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
        shutil.rmtree(tmp, ignore_errors=True)


async def test_bad_exit_raises(binary: Path) -> None:
    """A provider/auth failure (exit 3) is a harness error, not a score of 0."""
    tmp = Path(tempfile.mkdtemp(prefix="xibe-harbor-"))
    logs, inst = tmp / "logs", tmp / "inst"
    logs.mkdir()
    inst.mkdir()
    try:
        agent = xibe_agent.Xibe(
            logs_dir=logs, model_name="openai/fake-small",
            environment_logs_dir=PurePosixPath(str(logs)), binary=str(binary),
            base_url="http://127.0.0.1:9/v1",  # nothing listens on port 9
            extra_env={"OPENAI_API_KEY": "sk-test", "XIBE_NO_PREWARM": "1",
                       "XIBE_THREADS_DIR": str(tmp / "threads")},
            max_turns=2,
        )
        agent.install_dir = PurePosixPath(str(inst))
        env = LocalEnv(tmp, tmp)
        await agent.install(env)
        raised = None
        try:
            await asyncio.wait_for(agent.run("say hi", env, AgentContext()), 90)
        except Exception as exc:  # noqa: BLE001
            raised = exc
        rc = (logs / "xibe.exit").read_text().strip() if (logs / "xibe.exit").exists() else "?"
        check(raised is not None and rc not in ("0", "1", "5", "124"),
              f"run: unreachable provider raises (exit {rc}, {type(raised).__name__})")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_provider_mapping() -> None:
    def arg(model: str, **kw):
        a = xibe_agent.Xibe(logs_dir=Path(tempfile.mkdtemp()), model_name=model, **kw)
        try:
            return a._provider_arg()[0]
        except ValueError as exc:
            return f"error: {exc}"

    os.environ.setdefault("ANTHROPIC_API_KEY", "a")
    os.environ.setdefault("OPENROUTER_API_KEY", "r")
    check(arg("anthropic/claude-opus-4-5") == "anthropic", "provider: anthropic")
    check(arg("openrouter/qwen/qwen3-coder") == "openrouter", "provider: openrouter keeps the model's slash")
    check(arg("openai/gpt-5", base_url="https://h/v1") == "https://h/v1", "provider: base URL -> custom host")
    check(arg("anthropic/claude-opus-4-5", base_url="https://p/v1").startswith("error"),
          "provider: anthropic + base URL is refused, not sent as OpenAI")
    a = xibe_agent.Xibe(logs_dir=Path(tempfile.mkdtemp()), model_name="anthropic/x")
    check(a.parse_version("xibe 0.9.83\nlog: /root/.xibe/logs/xibe.log\n") == "0.9.83",
          "version: taken from the 'xibe X' line, not the log path")

    # --timeout follows the trial's agent timeout, read from config.json.
    trial = Path(tempfile.mkdtemp())
    task = trial / "task"
    task.mkdir()
    (task / "task.toml").write_text("[agent]\ntimeout_sec = 900.0\n")
    (trial / "agent").mkdir()
    cfg = {"task": {"path": str(task)}, "timeout_multiplier": 1.0,
           "agent_timeout_multiplier": None, "agent": {"override_timeout_sec": None}}
    (trial / "config.json").write_text(json.dumps(cfg))
    a = xibe_agent.Xibe(logs_dir=trial / "agent", model_name="anthropic/x")
    check(a._run_timeout() == "855s", f"timeout: 900 s task -> 855s ({a._run_timeout()})")
    cfg["agent_timeout_multiplier"] = 2.0
    (trial / "config.json").write_text(json.dumps(cfg))
    check(a._run_timeout() == "1710s", "timeout: agent multiplier applies")
    cfg["agent"] = {"override_timeout_sec": 100, "max_timeout_sec": 60}
    (trial / "config.json").write_text(json.dumps(cfg))
    check(a._run_timeout() == "90s", "timeout: override, then max, then multiplier")
    (trial / "config.json").unlink()
    check(a._run_timeout() == "24h", "timeout: no trial config -> 24h")


def main() -> int:
    arg = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "build/xibe")
    if arg.startswith("release"):
        # `release` or `release=0.9.83`: the download install() does by default.
        version = arg.partition("=")[2] or None
        probe = xibe_agent.Xibe(logs_dir=Path(tempfile.mkdtemp()), model_name="anthropic/x",
                                version=version)
        binary = probe._fetch_release(xibe_agent.ARCH[os.uname().machine])
        check(binary.is_file(), f"release: fetched and sha256-checked {binary}")
    else:
        binary = Path(arg).resolve()
    test_converter()
    test_provider_mapping()
    if binary.is_file():
        asyncio.run(test_end_to_end(binary))
        asyncio.run(test_bad_exit_raises(binary))
    else:
        print(f"skip end-to-end: no binary at {binary}")
    print(f"{failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
