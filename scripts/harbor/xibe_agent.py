"""Harbor integration that runs the real xibe CLI inside a task container.

Harbor (https://harborframework.com) runs Terminal-Bench and the other
harness benchmarks. Its built-in agents (claude-code, codex, opencode, pi)
install their CLI in the task container and drive it headless; this does the
same for xibe: it puts the static release binary in the container and runs
`xibe run` (the full agent loop, tools, subagents), not an ACP bridge.

    PYTHONPATH=scripts/harbor harbor run -d terminal-bench@2.0 \\
        -a xibe_agent:Xibe -m anthropic/claude-opus-4-5 -n 4

Options (--ak NAME=VALUE): version=0.9.83 (default: latest release),
binary=/path/to/static/xibe (upload a local build instead of a release),
reasoning_effort=high, max_turns=500. See scripts/harbor/README.md.
"""

from __future__ import annotations

import hashlib
import json
import shlex
import urllib.request
from pathlib import Path, PurePosixPath
from typing import Annotated, Any, Literal, override

from pydantic import AliasChoices, Field

from harbor.agents.agent_auth_resolution import (
    MissingModelCredentialError,
    ModelConnectionSpec,
    ProviderAccess,
)
from harbor.agents.capabilities import AgentCapabilities
from harbor.agents.installed.base import BaseInstalledAgent, with_prompt_template
from harbor.agents.options import Cli, InstalledAgentOptions
from harbor.environments.base import BaseEnvironment
from harbor.models.agent.context import AgentContext
from harbor.models.model_api_format import ModelApiFormat
from harbor.models.trajectories import (
    Agent,
    FinalMetrics,
    Metrics,
    Observation,
    ObservationResult,
    Step,
    ToolCall,
    Trajectory,
)
from harbor.utils.trajectory_utils import format_trajectory_json

REPO = "xibe-ai/xibe"
INSTALL_DIR = PurePosixPath("/installed-agent")
CACHE = Path.home() / ".cache" / "xibe-harbor"

# Harbor provider name -> xibe --provider id. Everything here reads its key
# from the provider's usual *_API_KEY variable (or OPENAI_API_KEY).
PROVIDERS = {
    "anthropic": "anthropic",
    "openai": "openai",
    "openrouter": "openrouter",
    "gemini": "gemini",
    "google": "gemini",
    "groq": "groq",
    "together": "together",
    "together_ai": "together",
    "cerebras": "cerebras",
    "deepseek": "deepseek",
    "xai": "xai",
    "mistral": "mistral",
    "fireworks": "fireworks",
    "fireworks_ai": "fireworks",
}

ARCH = {
    "x86_64": "x86_64", "amd64": "x86_64",
    "aarch64": "aarch64", "arm64": "aarch64",
    "i686": "i686", "i386": "i686",
}

# Exit codes that still end in a scorable workspace: 1 = gave up or ran out
# of turns, 5 = context full, 124 = its own --timeout. The verifier decides.
# 2 (bad usage), 3 (provider/auth) and the rest are harness errors.
SCORABLE_EXITS = (0, 1, 5, 124)


class XibeOptions(InstalledAgentOptions):
    reasoning_effort: Annotated[
        Literal["off", "low", "medium", "high", "xhigh", "max", "auto"] | None,
        Cli("--effort"),
    ] = Field(
        default="high",
        validation_alias=AliasChoices("reasoning_effort", "effort"),
        description="xibe --effort (off|low|medium|high|xhigh|max|auto), "
        "clamped to what the model takes.",
    )
    max_turns: Annotated[int | None, Cli("--max-turns")] = Field(
        default=500,
        ge=1,
        le=500,
        description="Model turns before xibe stops (xibe's own cap is 500).",
    )
    binary: str | None = Field(
        default=None,
        description="Host path of a Linux xibe binary to upload instead of a "
        "release download. It must run in the task image, so use a static "
        "(musl) build.",
    )


class Xibe(BaseInstalledAgent):
    capabilities = AgentCapabilities(base_url=True, reasoning_effort=True, atif=True)
    MODEL_CONNECTION = ModelConnectionSpec(
        default_provider="anthropic",
        agent_provider_access=ProviderAccess(
            api_key_candidate_names=["ANTHROPIC_API_KEY", "OPENAI_API_KEY"],
        ),
        supported_api_formats=[
            ModelApiFormat.ANTHROPIC_MESSAGES,
            ModelApiFormat.OPENAI_CHAT_COMPLETIONS,
        ],
        # A custom endpoint goes in as `--provider <url>`, never an env var.
        base_url_destination_names={"default": None},
    )

    options_model = XibeOptions
    options: XibeOptions

    # Where install() puts the binary (tests point it at a temp dir).
    install_dir: PurePosixPath = INSTALL_DIR

    OUTPUT = "xibe.jsonl"          # stream-json transcript (stdout)
    EVENTS = "xibe-events.jsonl"   # --events jsonl + diagnostics (stderr)
    EXIT = "xibe.exit"

    @staticmethod
    @override
    def name() -> str:
        return "xibe"

    @classmethod
    @override
    def check_model_credentials(cls, connection, *, kwargs, env, explicit_env=None):
        # Claude Pro/Max OAuth works too: xibe reads CLAUDE_CODE_OAUTH_TOKEN.
        if connection.api_key or connection.execution_base_url:
            return
        if (env or {}).get("CLAUDE_CODE_OAUTH_TOKEN"):
            return
        import os

        if connection.provider == "anthropic" and os.environ.get("CLAUDE_CODE_OAUTH_TOKEN"):
            return
        raise MissingModelCredentialError(
            f"xibe needs an API key for {connection.provider or 'the model'} "
            "(e.g. ANTHROPIC_API_KEY, OPENAI_API_KEY) or CLAUDE_CODE_OAUTH_TOKEN"
        )

    @override
    def get_version_command(self) -> str | None:
        return f"{self.install_dir}/xibe --version 2>/dev/null || xibe --version"

    @override
    def parse_version(self, stdout: str) -> str:
        # `xibe --version` prints "xibe 0.9.83" then a "log: <path>" line.
        for line in stdout.splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] == "xibe":
                return parts[1]
        return stdout.strip().splitlines()[0].strip() if stdout.strip() else ""

    # ── install ─────────────────────────────────────────────────────────

    def _release_tag(self) -> str:
        if self._version and self._version != "latest":
            return self._version if self._version.startswith("v") else f"v{self._version}"
        req = urllib.request.Request(
            f"https://api.github.com/repos/{REPO}/releases/latest",
            headers={"Accept": "application/vnd.github+json", "User-Agent": "xibe-harbor"},
        )
        with urllib.request.urlopen(req, timeout=30) as r:
            return json.load(r)["tag_name"]

    def _fetch_release(self, arch: str) -> Path:
        """Download (once per tag) and SHA256-check the release binary."""
        tag = self._release_tag()
        asset = f"xibe-linux-{arch}"
        dest = CACHE / tag / asset
        if dest.is_file():
            return dest
        base = f"https://github.com/{REPO}/releases/download/{tag}"
        dest.parent.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(f"{base}/SHA256SUMS", timeout=60) as r:
            sums = r.read().decode()
        want = next(
            (l.split()[0] for l in sums.splitlines() if l.split()[-1:] == [asset]), None
        )
        if want is None:
            raise RuntimeError(f"{tag} has no {asset} in SHA256SUMS")
        with urllib.request.urlopen(f"{base}/{asset}", timeout=300) as r:
            data = r.read()
        got = hashlib.sha256(data).hexdigest()
        if got != want:
            raise RuntimeError(f"{asset} {tag}: sha256 {got} != {want}")
        tmp = dest.with_suffix(".part")
        tmp.write_bytes(data)
        tmp.replace(dest)
        return dest

    @override
    async def install(self, environment: BaseEnvironment) -> None:
        # The static binary verifies TLS against the system CA store, which
        # slim task images often lack ("certificate verify failed"). Only
        # reach for the package manager when there is no bundle: apt can
        # fail inside a task image, and that must not cost a trial.
        has_ca = await environment.exec(
            command="for f in /etc/ssl/certs/ca-certificates.crt /etc/pki/tls/certs/ca-bundle.crt "
            "/etc/ssl/cert.pem; do [ -s $f ] && exit 0; done; exit 1",
            user="root",
        )
        if has_ca.return_code != 0:
            await self.ensure_system_dependencies(environment, ("ca_certificates",))
        if self.options.binary:
            local = Path(self.options.binary).expanduser()
            if not local.is_file():
                raise FileNotFoundError(f"xibe binary not found: {local}")
        else:
            res = await self.exec_as_root(environment, command="uname -m")
            machine = (res.stdout or "").strip().splitlines()[-1:] or [""]
            arch = ARCH.get(machine[0].strip())
            if arch is None:
                raise RuntimeError(f"no xibe release for architecture {machine[0]!r}")
            local = self._fetch_release(arch)
        target = (self.install_dir / "xibe").as_posix()
        await environment.upload_file(local, target)
        await self.exec_as_root(
            environment,
            command=f"chmod 755 {shlex.quote(target)} && {shlex.quote(target)} --version",
        )

    # ── run ─────────────────────────────────────────────────────────────

    def _provider_arg(self) -> tuple[str, dict[str, str]]:
        """The --provider value and the env that carries its credential."""
        access = self.model_connection
        env = dict(access.env)
        if access.execution_base_url:
            # xibe's Anthropic transport has no endpoint override; only an
            # OpenAI-compatible server can be a custom provider.
            if (access.provider == "anthropic"
                    and access.model_api_format != ModelApiFormat.OPENAI_CHAT_COMPLETIONS):
                raise ValueError(
                    "xibe can't send Anthropic Messages to a custom base URL; unset "
                    "ANTHROPIC_BASE_URL / --base-url, or use an OpenAI-compatible endpoint"
                )
            # Custom OpenAI-compatible endpoint: xibe takes the URL as the
            # provider and reads the key from OPENAI_API_KEY.
            if access.api_key:
                env["OPENAI_API_KEY"] = access.api_key
            return access.execution_base_url, env
        provider = access.provider or "anthropic"
        xibe_id = PROVIDERS.get(provider)
        if xibe_id is None:
            raise ValueError(
                f"xibe has no built-in provider for {provider!r}; pass --base-url "
                "for an OpenAI-compatible endpoint"
            )
        if xibe_id == "anthropic":
            import os

            tok = self._get_env("CLAUDE_CODE_OAUTH_TOKEN") or os.environ.get(
                "CLAUDE_CODE_OAUTH_TOKEN"
            )
            if tok and not access.api_key:
                env["CLAUDE_CODE_OAUTH_TOKEN"] = tok
        return xibe_id, env

    def _agent_timeout_sec(self) -> float | None:
        """The trial's agent timeout, resolved like Harbor's Trial does.

        Harbor only hands it to the oracle agent, but the trial writes its
        config.json next to our logs_dir before the agent runs.
        """
        import tomllib

        try:
            cfg = json.loads((Path(self.logs_dir).parent / "config.json").read_text())
            agent = cfg.get("agent") or {}
            base = agent.get("override_timeout_sec")
            if base is None:
                task = Path(cfg["task"]["path"]) / "task.toml"
                base = (tomllib.loads(task.read_text()).get("agent") or {}).get("timeout_sec")
            if base is None:
                return None
            base = min(float(base), float(agent.get("max_timeout_sec") or "inf"))
            mult = cfg.get("agent_timeout_multiplier")
            if mult is None:
                mult = cfg.get("timeout_multiplier", 1.0)
            return base * float(mult)
        except (OSError, KeyError, TypeError, ValueError, tomllib.TOMLDecodeError):
            return None

    def _run_timeout(self) -> str:
        """--timeout for xibe: the agent timeout less a margin to finish in."""
        sec = self._agent_timeout_sec()
        if sec is None:
            return "24h"
        return f"{max(60, int(sec - max(30.0, sec * 0.05)))}s"

    def build_command(self, provider: str, model_id: str) -> str:
        logs = self.environment_logs_dir
        flags = [
            "--provider", shlex.quote(provider),
            "-m", shlex.quote(model_id),
            # The container is the sandbox and the task may touch any path.
            "--sandbox", "off",
            "--workspace", "/",
            "--output-format", "stream-json",
            "--events", "jsonl",
            # The task's real deadline, so the budget line in xibe's prompt
            # matches it and xibe stops itself (exit 124) before Harbor's kill.
            "--timeout", self._run_timeout(),
        ]
        extra = self.build_cli_flags()
        if self.options.disable_web_search:
            extra = (extra + " --no-network").strip()
        out = shlex.quote((logs / self.OUTPUT).as_posix())
        err = shlex.quote((logs / self.EVENTS).as_posix())
        rc_file = shlex.quote((logs / self.EXIT).as_posix())
        ok = "|".join(str(c) for c in SCORABLE_EXITS)
        # The instruction goes in on stdin from an env var, so it is in no
        # process's argv: a task's `pkill -f <word>` can't hit the agent.
        return (
            f"mkdir -p {shlex.quote(logs.as_posix())}; "
            # The installed copy first; with skip_install, whatever the image has.
            f"X={shlex.quote((self.install_dir / 'xibe').as_posix())}; "
            '[ -x "$X" ] || X=$(command -v xibe) || { echo "xibe: not installed" >&2; exit 127; }; '
            'printf "%s" "$XIBE_HARBOR_TASK" | '
            f"\"$X\" run - {' '.join(flags)} {extra} >{out} 2>{err}; "
            f"rc=$?; echo $rc >{rc_file}; "
            f"case $rc in {ok}) exit 0;; *) tail -n 20 {err} >&2; exit $rc;; esac"
        )

    @override
    @with_prompt_template
    async def run(
        self,
        instruction: str,
        environment: BaseEnvironment,
        context: AgentContext,
    ) -> None:
        if not self.model_name:
            raise ValueError("Model name must look like provider/model")
        model_id = self.model_connection.model_id or self._parse_model_name(self.model_name)[1]
        provider, env = self._provider_arg()
        env["XIBE_HARBOR_TASK"] = instruction
        self._instruction = instruction
        env.setdefault("XIBE_NO_UPDATE_CHECK", "1")
        await self.exec_as_agent(
            environment, command=self.build_command(provider, model_id), env=env
        )

    # ── results ─────────────────────────────────────────────────────────

    @override
    def populate_context_post_run(self, context: AgentContext) -> None:
        path = self.logs_dir / self.OUTPUT
        if not path.is_file():
            return
        try:
            traj = stream_json_to_atif(
                path.read_text(errors="replace"),
                version=self.version() or "unknown",
                model=self.model_name,
                instruction=getattr(self, "_instruction", None),
            )
        except Exception:
            self.logger.exception("could not convert xibe's transcript to ATIF")
            return
        if traj is None:
            return
        (self.logs_dir / "trajectory.json").write_text(
            format_trajectory_json(traj.to_json_dict())
        )
        fm = traj.final_metrics
        if fm is not None:
            context.n_input_tokens = fm.total_prompt_tokens or 0
            context.n_cache_tokens = fm.total_cached_tokens or 0
            context.n_output_tokens = fm.total_completion_tokens or 0
            extra = fm.extra or {}
            context.metadata = {
                **(context.metadata or {}),
                **{k: extra[k] for k in ("num_turns", "duration_ms", "subtype") if k in extra},
            }


def _usage(u: dict[str, Any] | None) -> tuple[int, int, int]:
    """(prompt incl. cache, cached, completion) from an Anthropic-shape usage."""
    u = u or {}
    fresh = int(u.get("input_tokens") or 0)
    read = int(u.get("cache_read_input_tokens") or 0)
    made = int(u.get("cache_creation_input_tokens") or 0)
    return fresh + read + made, read, int(u.get("output_tokens") or 0)


def _text(content: Any) -> str:
    if isinstance(content, str):
        return content
    if isinstance(content, list):
        return "\n".join(
            p.get("text", "") for p in content if isinstance(p, dict) and p.get("type") == "text"
        )
    return "" if content is None else json.dumps(content)


def stream_json_to_atif(
    text: str, *, version: str, model: str | None, instruction: str | None = None
) -> Trajectory | None:
    """Convert `xibe run --output-format stream-json` output to an ATIF trajectory."""
    events = []
    for line in text.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            events.append(json.loads(line))
        except json.JSONDecodeError:
            continue
    if not events:
        return None

    steps: list[Step] = []
    by_call: dict[str, Step] = {}
    session_id = None
    result: dict[str, Any] | None = None
    model_name = model
    if instruction:
        steps.append(Step(step_id=1, source="user", message=instruction))

    for ev in events:
        kind = ev.get("type")
        session_id = ev.get("session_id") or session_id
        if kind == "result":
            result = ev
        elif kind == "assistant":
            msg = ev.get("message") or {}
            model_name = msg.get("model") or model_name
            texts, thoughts, calls = [], [], []
            for b in msg.get("content") or []:
                t = b.get("type")
                if t == "text":
                    texts.append(b.get("text", ""))
                elif t == "thinking":
                    thoughts.append(b.get("thinking", ""))
                elif t == "tool_use":
                    calls.append(
                        ToolCall(
                            tool_call_id=str(b.get("id") or f"call_{len(by_call)}"),
                            function_name=str(b.get("name") or "?"),
                            arguments=b.get("input") if isinstance(b.get("input"), dict) else {},
                        )
                    )
            prompt, cached, completion = _usage(msg.get("usage"))
            step = Step(
                step_id=len(steps) + 1,
                source="agent",
                model_name=msg.get("model"),
                message="\n".join(texts),
                reasoning_content="\n".join(thoughts) or None,
                tool_calls=calls or None,
                metrics=Metrics(
                    prompt_tokens=prompt, cached_tokens=cached, completion_tokens=completion
                ),
            )
            steps.append(step)
            for c in calls:
                by_call[c.tool_call_id] = step
        elif kind == "user":
            for b in (ev.get("message") or {}).get("content") or []:
                if not isinstance(b, dict) or b.get("type") != "tool_result":
                    continue
                cid = str(b.get("tool_use_id") or "")
                step = by_call.get(cid)
                if step is None:
                    continue
                if step.observation is None:
                    step.observation = Observation(results=[])
                step.observation.results.append(
                    ObservationResult(
                        source_call_id=cid,
                        content=_text(b.get("content")),
                        extra={"is_error": True} if b.get("is_error") else None,
                    )
                )

    agent_steps = [s for s in steps if s.source == "agent"]
    if result is not None:
        prompt, cached, completion = _usage(result.get("usage"))
    else:
        prompt = sum(s.metrics.prompt_tokens or 0 for s in agent_steps if s.metrics)
        cached = sum(s.metrics.cached_tokens or 0 for s in agent_steps if s.metrics)
        completion = sum(s.metrics.completion_tokens or 0 for s in agent_steps if s.metrics)
    extra = {}
    if result is not None:
        extra = {
            k: result[k] for k in ("num_turns", "duration_ms", "duration_api_ms", "subtype", "is_error")
            if k in result
        }
    return Trajectory(
        session_id=session_id,
        agent=Agent(name="xibe", version=version, model_name=model_name),
        steps=steps,
        final_metrics=FinalMetrics(
            total_prompt_tokens=prompt,
            total_cached_tokens=cached,
            total_completion_tokens=completion,
            total_steps=len(steps),
            extra=extra or None,
        ),
    )
