#!/usr/bin/env python3
import argparse
import json
import os
import re
import shutil
import ssl
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zipfile
from datetime import datetime, timezone
from pathlib import Path

BUILD_INPUT_PREFIXES = ("src/", "include/", "third_party/")
BUILD_INPUT_FILES = {"CMakeLists.txt", "CMakePresets.json", ".gitmodules", "entry_point.cpp"}
ARTIFACT_NAME = "linux-x64-release"
MODULE_NAME = "selenite_vjit_linux64.so"
ACTIVE_STATES = ("queued", "in_progress", "waiting", "pending", "requested")


class NoRedirectHandler(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def utc_now():
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def sanitize_text(value, limit=400):
    text = str(value)
    text = re.sub(r"(https?://[^\s?#]+)\?[^\s]*", r"\1?[redacted]", text)
    text = re.sub(r"(?i)(bearer\s+)[A-Za-z0-9._~+/=-]+", r"\1[redacted]", text)
    text = re.sub(r"\b(?:gh[pousr]_[A-Za-z0-9_]+|github_pat_[A-Za-z0-9_]+)\b", "[redacted]", text)
    text = re.sub(r"(?i)(token|password|secret|authorization)\s*[:=]\s*\S+", r"\1=[redacted]", text)
    if len(text) > limit:
        text = text[:limit] + "..."
    return text


def log(message):
    print(f"[{utc_now()}] {message}", flush=True)


def run_command(args, cwd=None, timeout=60, check=True):
    env = os.environ.copy()
    env.setdefault("GIT_TERMINAL_PROMPT", "0")
    result = subprocess.run(
        [str(part) for part in args],
        cwd=str(cwd) if cwd else None,
        capture_output=True,
        text=True,
        timeout=timeout,
        env=env,
    )
    if check and result.returncode != 0:
        detail = (result.stderr or result.stdout or "").strip()
        raise RuntimeError(sanitize_text(f"{' '.join(str(part) for part in args)} failed: {detail[-500:]}"))
    return result


def git_output(repo, args, timeout=60, check=True):
    result = run_command(["git", "-C", str(repo)] + list(args), timeout=timeout, check=check)
    return result.stdout.strip()


def read_text(path):
    try:
        return Path(path).read_text(encoding="utf-8")
    except OSError:
        return None


def atomic_write(path, data, mode=0o644):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temp_path = tempfile.mkstemp(dir=str(path.parent), prefix=path.name + ".", suffix=".tmp")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(data)
        os.chmod(temp_path, mode)
        os.replace(temp_path, path)
    except BaseException:
        try:
            os.unlink(temp_path)
        except OSError:
            pass
        raise


def write_json(path, payload):
    atomic_write(path, json.dumps(payload, indent=2) + "\n", 0o644)


def load_json(path, default):
    try:
        with open(path, "r", encoding="utf-8") as handle:
            value = json.load(handle)
            if isinstance(value, dict):
                return value
    except (OSError, ValueError):
        pass
    return default


def read_module_env(path):
    values = {}
    text = read_text(path)
    if not text:
        return values
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        values[key.strip()] = value.strip()
    return values


def write_module_env(path, module_path, source, sha):
    lines = []
    if module_path:
        lines.append(f"SELENITE_MODULE_PATH={module_path}")
    if source:
        lines.append(f"POC_MODULE_SOURCE={source}")
    if sha:
        lines.append(f"POC_MODULE_SHA={sha}")
    content = "\n".join(lines)
    if content:
        content += "\n"
    atomic_write(path, content, 0o644)


def load_token(args):
    env_token = os.environ.get("GITHUB_TOKEN", "").strip()
    if env_token:
        return env_token
    candidates = []
    if args.token_file:
        candidates.append(Path(args.token_file))
    env_file = os.environ.get("GITHUB_TOKEN_FILE", "").strip()
    if env_file:
        candidates.append(Path(env_file))
    candidates.append(Path("/etc/selenite-poc/github-token"))
    for candidate in candidates:
        token = read_text(candidate)
        if token and token.strip():
            return token.strip()
    return None


def repo_info(repo, branch, sha):
    short = git_output(repo, ["rev-parse", "--short=7", "HEAD"], check=False)
    subject = git_output(repo, ["log", "-1", "--format=%s"], check=False)
    committed_at = git_output(repo, ["log", "-1", "--format=%cI"], check=False)
    return {
        "sha": sha,
        "short": short or (sha[:7] if sha else None),
        "branch": branch,
        "subject": subject or None,
        "committed_at": committed_at or None,
    }


def remote_branch_sha(repo, branch):
    result = run_command(["git", "-C", str(repo), "ls-remote", "origin", f"refs/heads/{branch}"], timeout=30, check=False)
    if result.returncode != 0:
        return None
    lines = result.stdout.strip().splitlines()
    if not lines:
        return None
    parts = lines[0].split()
    return parts[0] if parts else None


def remote_head_sha(url):
    result = run_command(["git", "ls-remote", url, "HEAD"], timeout=30, check=False)
    if result.returncode != 0:
        return None
    lines = result.stdout.strip().splitlines()
    if not lines:
        return None
    parts = lines[0].split()
    return parts[0] if parts else None


def changed_files(repo, old_sha, new_sha):
    if not old_sha or not new_sha or old_sha == new_sha:
        return []
    output = git_output(repo, ["diff", "--name-only", f"{old_sha}..{new_sha}"], check=False)
    return [line.strip() for line in output.splitlines() if line.strip()]


def needs_module(files):
    for path in files:
        if path in BUILD_INPUT_FILES:
            return True
        for prefix in BUILD_INPUT_PREFIXES:
            if path.startswith(prefix):
                return True
    return False


def sync_submodules(repo):
    if not (Path(repo) / ".gitmodules").is_file():
        return
    run_command(["git", "-C", str(repo), "submodule", "sync", "--recursive"], timeout=120)
    run_command(["git", "-C", str(repo), "submodule", "update", "--init", "--recursive", "--force"], timeout=600)


def fast_forward(repo, sha, allow_reset):
    previous = git_output(repo, ["rev-parse", "HEAD"], timeout=30, check=False)
    dirty = git_output(repo, ["status", "--porcelain", "--untracked-files=no"], check=False)
    if dirty:
        if not allow_reset:
            raise RuntimeError("repository has local changes")
        run_command(["git", "-C", str(repo), "reset", "--hard", sha], timeout=60)
    else:
        result = run_command(["git", "-C", str(repo), "merge", "--ff-only", sha], timeout=60, check=False)
        if result.returncode != 0:
            if allow_reset:
                run_command(["git", "-C", str(repo), "reset", "--hard", sha], timeout=60)
            else:
                detail = (result.stderr or result.stdout or "").strip()
                raise RuntimeError(f"fast-forward to {sha[:7]} failed: {detail[-300:]}")
    try:
        sync_submodules(repo)
    except Exception:
        if previous and previous != sha:
            run_command(["git", "-C", str(repo), "reset", "--hard", previous], timeout=60, check=False)
            try:
                sync_submodules(repo)
            except Exception:
                pass
        raise


def restore_checkout(repo, sha):
    result = run_command(["git", "-C", str(repo), "reset", "--hard", sha], timeout=60, check=False)
    if result.returncode != 0:
        log(f"rollback to {sha[:7]} failed")
        return
    try:
        sync_submodules(repo)
    except Exception as error:
        log(f"submodule rollback to {sha[:7]} failed: {sanitize_text(error)}")


def sync_wiki(wiki_dir, wiki_url, target_sha):
    run_command(["git", "-C", str(wiki_dir), "fetch", "--depth", "1", wiki_url, "HEAD"], timeout=120)
    run_command(["git", "-C", str(wiki_dir), "reset", "--hard", target_sha], timeout=60)


def install_module(source, destination):
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    temp_path = destination.with_name(destination.name + ".tmp")
    shutil.copyfile(source, temp_path)
    if temp_path.stat().st_size < 1024 * 1024:
        temp_path.unlink()
        raise RuntimeError("module binary is unexpectedly small")
    os.chmod(temp_path, 0o755)
    os.replace(temp_path, destination)


def install_artifact_module(zip_path, destination):
    destination = Path(destination)
    with zipfile.ZipFile(zip_path) as archive:
        candidates = [name for name in archive.namelist() if Path(name).name == MODULE_NAME]
        if not candidates:
            raise RuntimeError(f"artifact does not contain {MODULE_NAME}")
        destination.parent.mkdir(parents=True, exist_ok=True)
        temp_path = destination.with_name(destination.name + ".tmp")
        try:
            with archive.open(candidates[0]) as source, open(temp_path, "wb") as target:
                shutil.copyfileobj(source, target)
            if temp_path.stat().st_size < 1024 * 1024:
                raise RuntimeError("artifact module is unexpectedly small")
            os.chmod(temp_path, 0o755)
            os.replace(temp_path, destination)
        except BaseException:
            try:
                temp_path.unlink()
            except OSError:
                pass
            raise


def build_module(repo, target, destination):
    log(f"configuring linux-x64 preset in {repo}")
    run_command(["cmake", "--preset", "linux-x64"], cwd=repo, timeout=180)
    log(f"building target {target}")
    run_command(["cmake", "--build", "build/linux-x64", "--target", target, "--parallel"], cwd=repo, timeout=3600)
    built = Path(repo) / "build" / "linux-x64" / "bin" / "Release" / MODULE_NAME
    if not built.is_file():
        raise RuntimeError(f"local build did not produce {MODULE_NAME}")
    install_module(built, destination)


def restart_service(service, health_url, timeout=30.0):
    run_command(["systemctl", "restart", service], timeout=90)
    deadline = time.time() + timeout
    context = ssl._create_unverified_context() if health_url.startswith("https://") else None
    last_error = None
    while time.time() < deadline:
        try:
            kwargs = {"timeout": 3.0}
            if context is not None:
                kwargs["context"] = context
            with urllib.request.urlopen(health_url, **kwargs) as response:
                if response.status == 200:
                    return
        except Exception as error:
            last_error = error
        time.sleep(0.5)
    raise RuntimeError(f"health check {health_url} failed: {last_error}")


class GitHubClient:
    def __init__(self, slug, workflow, branch, token):
        self.slug = slug
        self.workflow = workflow
        self.branch = branch
        self.token = token
        self.runs = []
        self.etag = None
        self.last_fetch = 0.0
        self.remaining = 59
        self.reset = 0.0
        self.error = None

    def headers(self, extra=None):
        headers = {
            "User-Agent": "selenite-poc-updater",
            "Accept": "application/vnd.github+json",
        }
        if self.token:
            headers["Authorization"] = f"Bearer {self.token}"
        if extra:
            headers.update(extra)
        return headers

    def read_rate(self, headers):
        try:
            self.remaining = int(headers.get("x-ratelimit-remaining", self.remaining))
        except (TypeError, ValueError):
            pass
        try:
            reset = headers.get("x-ratelimit-reset")
            if reset:
                self.reset = float(reset)
        except (TypeError, ValueError):
            pass

    def refresh(self, force=False):
        interval = 15.0 if self.token else 90.0
        now = time.time()
        if not force and self.runs and now - self.last_fetch < interval:
            return self.runs
        if not self.token and self.remaining <= 3 and now < self.reset:
            return self.runs
        url = f"https://api.github.com/repos/{self.slug}/actions/workflows/{self.workflow}/runs?branch={self.branch}&per_page=10"
        extra = {}
        if self.etag:
            extra["If-None-Match"] = self.etag
        request = urllib.request.Request(url, headers=self.headers(extra))
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                self.read_rate(response.headers)
                payload = json.loads(response.read().decode("utf-8"))
                self.etag = response.headers.get("ETag")
        except urllib.error.HTTPError as error:
            self.read_rate(error.headers)
            if error.code == 304:
                self.last_fetch = now
                self.error = None
                return self.runs
            self.error = sanitize_text(f"GitHub API {error.code}")
            return self.runs
        except Exception as error:
            self.error = sanitize_text(error)
            return self.runs
        runs = payload.get("workflow_runs", [])
        self.runs = [self.compact_run(run) for run in runs]
        self.last_fetch = now
        self.error = None
        return self.runs

    @staticmethod
    def compact_run(run):
        return {
            "id": run.get("id"),
            "head_sha": run.get("head_sha"),
            "status": run.get("status"),
            "conclusion": run.get("conclusion"),
            "event": run.get("event"),
            "name": run.get("name"),
            "url": run.get("html_url"),
            "created_at": run.get("created_at"),
            "updated_at": run.get("updated_at"),
        }

    def latest(self):
        return self.runs[0] if self.runs else None

    def run_for_sha(self, sha):
        for run in self.runs:
            if run.get("head_sha") == sha and run.get("event") in ("push", "workflow_dispatch"):
                return run
        return None

    def status_payload(self):
        run = self.latest()
        if not run:
            payload = {"available": False}
            if self.error:
                payload["error"] = self.error
            return payload
        payload = {
            "available": True,
            "id": run.get("id"),
            "status": run.get("status"),
            "conclusion": run.get("conclusion"),
            "event": run.get("event"),
            "head_sha": run.get("head_sha"),
            "short": (run.get("head_sha") or "")[:7],
            "url": run.get("url"),
            "created_at": run.get("created_at"),
            "updated_at": run.get("updated_at"),
        }
        if self.error:
            payload["error"] = sanitize_text(self.error)
        return payload

    def artifact(self, run_id):
        url = f"https://api.github.com/repos/{self.slug}/actions/runs/{run_id}/artifacts?per_page=100"
        request = urllib.request.Request(url, headers=self.headers())
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                self.read_rate(response.headers)
                payload = json.loads(response.read().decode("utf-8"))
        except Exception as error:
            raise RuntimeError(sanitize_text(f"failed to list artifacts for run {run_id}: {error}")) from error
        for artifact in payload.get("artifacts", []):
            if artifact.get("name") == ARTIFACT_NAME and not artifact.get("expired"):
                return artifact
        return None

    def download_artifact(self, artifact, destination):
        if not self.token:
            raise RuntimeError("a GitHub token is required to download workflow artifacts")
        archive_url = artifact.get("archive_download_url") or (
            f"https://api.github.com/repos/{self.slug}/actions/artifacts/{artifact.get('id')}/zip"
        )
        request = urllib.request.Request(archive_url, headers=self.headers())
        opener = urllib.request.build_opener(NoRedirectHandler)
        location = None
        try:
            with opener.open(request, timeout=60) as response:
                with open(destination, "wb") as handle:
                    shutil.copyfileobj(response, handle)
        except urllib.error.HTTPError as error:
            if error.code in (301, 302, 303, 307, 308) and error.headers.get("Location"):
                location = error.headers.get("Location")
            else:
                raise RuntimeError(sanitize_text(f"artifact download failed with HTTP {error.code}")) from None
        if location:
            download_request = urllib.request.Request(location, headers={"User-Agent": "selenite-poc-updater"})
            try:
                with urllib.request.urlopen(download_request, timeout=300) as response, open(destination, "wb") as handle:
                    shutil.copyfileobj(response, handle)
            except Exception as error:
                raise RuntimeError(sanitize_text(f"artifact download failed: {error}")) from None


def set_state(status, status_file, state, message, error=None):
    status["state"] = state
    status["message"] = sanitize_text(message)
    status["updated_at"] = utc_now()
    if error is not None:
        status["error"] = sanitize_text(error)
    else:
        status.pop("error", None)
    write_json(status_file, status)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", default=str(Path(__file__).resolve().parent.parent))
    parser.add_argument("--branch", default="develop")
    parser.add_argument("--service", default="selenite-poc")
    parser.add_argument("--status-file", default="/var/lib/selenite-poc/status.json")
    parser.add_argument("--state-file", default=None)
    parser.add_argument("--module-dir", default="/var/lib/selenite-poc/modules")
    parser.add_argument("--module-env", default="/etc/selenite-poc/module.env")
    parser.add_argument("--wiki-dir", default=None)
    parser.add_argument("--wiki-url", default="https://github.com/blueshank-gh/selenite.wiki.git")
    parser.add_argument("--health-url", default="https://127.0.0.1/health")
    parser.add_argument("--interval", type=float, default=15.0)
    parser.add_argument("--failure-cooldown", type=float, default=300.0)
    parser.add_argument("--github-repo", default="blueshank-gh/selenite")
    parser.add_argument("--workflow", default="ci.yml")
    parser.add_argument("--build-target", default="selenite_vjit")
    parser.add_argument("--token-file", default=None)
    parser.add_argument("--self-service", default=None)
    parser.add_argument("--reset-dirty", action="store_true")
    args = parser.parse_args()

    repo = Path(args.repo).resolve()
    status_file = Path(args.status_file).resolve()
    state_file = Path(args.state_file).resolve() if args.state_file else status_file.with_name("updater-state.json")
    module_dir = Path(args.module_dir).resolve()
    module_env = Path(args.module_env).resolve()
    wiki_dir = Path(args.wiki_dir).resolve() if args.wiki_dir else None
    token = load_token(args)
    client = GitHubClient(args.github_repo, args.workflow, args.branch, token)
    state = load_json(state_file, {})

    status = {
        "available": True,
        "state": "starting",
        "message": "Updater starting",
        "branch": args.branch,
        "local": None,
        "remote": None,
        "ci": None,
        "module": {},
        "last_update": state.get("last_update"),
    }

    module_env_values = read_module_env(module_env)
    if not state.get("module_path"):
        state["module_path"] = module_env_values.get("SELENITE_MODULE_PATH")
    if not state.get("module_source"):
        state["module_source"] = module_env_values.get("POC_MODULE_SOURCE")
    if not state.get("module_sha"):
        state["module_sha"] = module_env_values.get("POC_MODULE_SHA")
    if not state.get("module_path"):
        candidate = repo / "build" / "linux-x64" / "bin" / "Release" / MODULE_NAME
        if candidate.is_file():
            state["module_path"] = str(candidate)
            state["module_source"] = state.get("module_source") or "local"
    if state.get("module_path"):
        status["module"] = {
            "source": state.get("module_source") or "local",
            "sha": state.get("module_sha"),
        }

    log("updater started")
    while True:
        local_sha = None
        remote_sha = None
        try:
            dirty = git_output(repo, ["status", "--porcelain", "--untracked-files=no"], check=False)
            local_sha = git_output(repo, ["rev-parse", "HEAD"], timeout=30)
            status["local"] = repo_info(repo, args.branch, local_sha)
            remote_sha = remote_branch_sha(repo, args.branch)
            if not remote_sha:
                raise RuntimeError(f"cannot resolve origin/{args.branch}")
            status["remote"] = {"sha": remote_sha, "short": remote_sha[:7]}

            wiki_current = None
            wiki_remote = None
            if wiki_dir and wiki_dir.is_dir():
                wiki_current = git_output(wiki_dir, ["rev-parse", "HEAD"], check=False) or None
                wiki_remote = remote_head_sha(args.wiki_url)
            wiki_changed = bool(wiki_remote and wiki_remote != wiki_current)

            client.refresh()
            status["ci"] = client.status_payload()
            if state.get("module_path"):
                status["module"] = {
                    "source": state.get("module_source") or "local",
                    "sha": state.get("module_sha"),
                }
            status["last_update"] = state.get("last_update")
            status["checked_at"] = utc_now()

            if not state.get("deployed_sha"):
                state["deployed_sha"] = local_sha
                save_state = True
            else:
                save_state = False

            wiki_updated = False
            if wiki_changed and wiki_dir:
                previous_wiki = wiki_current
                set_state(status, status_file, "pulling", "Updating wiki documentation")
                log(f"updating wiki to {(wiki_remote or 'unknown')[:7]}")
                try:
                    sync_wiki(wiki_dir, args.wiki_url, wiki_remote)
                    set_state(status, status_file, "restarting", f"Restarting {args.service} for wiki update")
                    log(f"restarting {args.service} for wiki update")
                    restart_service(args.service, args.health_url)
                except Exception:
                    if previous_wiki:
                        git_output(wiki_dir, ["reset", "--hard", previous_wiki], check=False)
                    try:
                        restart_service(args.service, args.health_url)
                    except Exception:
                        pass
                    raise
                state["wiki_sha"] = wiki_remote
                state["last_update"] = {
                    "sha": local_sha,
                    "short": local_sha[:7],
                    "at": utc_now(),
                    "source": "wiki",
                    "files": ["wiki"],
                }
                write_json(state_file, state)
                status["last_update"] = state["last_update"]
                log(f"updated wiki documentation at {wiki_remote[:7]}")
                wiki_current = wiki_remote
                wiki_changed = False
                wiki_updated = True

            if dirty and remote_sha == local_sha:
                status["dirty"] = dirty.splitlines()[:5]
                if wiki_updated:
                    set_state(status, status_file, "idle", f"Updated wiki documentation at {local_sha[:7]} with local working tree changes")
                else:
                    set_state(status, status_file, "idle", f"Serving {local_sha[:7]} with local working tree changes")
                if save_state:
                    write_json(state_file, state)
                time.sleep(args.interval)
                continue
            else:
                status.pop("dirty", None)

            if remote_sha == local_sha and not wiki_changed:
                ci = status.get("ci") or {}
                if wiki_updated:
                    message = f"Updated wiki documentation at {local_sha[:7]}"
                else:
                    message = f"Up to date at {local_sha[:7]} on {args.branch}"
                if not wiki_updated and ci.get("head_sha") == local_sha and ci.get("status") in ACTIVE_STATES:
                    message = f"Up to date at {local_sha[:7]}; CI is {ci.get('status')}"
                set_state(status, status_file, "idle", message)
                if save_state:
                    write_json(state_file, state)
                time.sleep(args.interval)
                continue

            failed_sha = state.get("failed_sha")
            failed_until = float(state.get("failed_until", 0) or 0)
            if failed_sha == remote_sha and time.time() < failed_until:
                reason = state.get("failed_reason", "previous attempt failed")
                set_state(status, status_file, "error", f"Waiting before retrying {remote_sha[:7]}: {reason}")
                time.sleep(args.interval)
                continue

            repo_changed = remote_sha != local_sha
            previous_env = read_text(module_env)
            changed_list = []
            new_module = None
            old_sha = local_sha

            if repo_changed:
                if dirty and not args.reset_dirty:
                    raise RuntimeError("repository has local changes")
                set_state(status, status_file, "pulling", f"Fetching {args.branch} from origin")
                log(f"pulling {args.branch} at {remote_sha[:7]}")
                run_command(["git", "-C", str(repo), "fetch", "--prune", "origin", args.branch], timeout=120)
                fetched_sha = git_output(repo, ["rev-parse", f"origin/{args.branch}"], timeout=30)
                if fetched_sha != remote_sha:
                    remote_sha = fetched_sha
                    status["remote"] = {"sha": remote_sha, "short": remote_sha[:7]}
                changed_list = changed_files(repo, old_sha, remote_sha)
                module_changed = needs_module(changed_list)

                if module_changed:
                    client.refresh()
                    status["ci"] = client.status_payload()
                    run = client.run_for_sha(remote_sha)
                    if run is None or run.get("status") != "completed":
                        set_state(status, status_file, "waiting_ci", f"Waiting for CI on {remote_sha[:7]}")
                        time.sleep(args.interval)
                        continue
                    if run.get("conclusion") != "success":
                        reason = f"CI {run.get('conclusion') or run.get('status')}"
                        set_state(status, status_file, "ci_failed", f"{reason} for {remote_sha[:7]}")
                        time.sleep(args.interval)
                        continue
                    destination = module_dir / remote_sha / MODULE_NAME
                    if client.token:
                        artifact = client.artifact(run["id"])
                        if artifact:
                            set_state(status, status_file, "downloading", f"Fetching CI artifact for {remote_sha[:7]}")
                            log(f"downloading CI artifact for {remote_sha[:7]}")
                            module_dir.mkdir(parents=True, exist_ok=True)
                            temp_dir = Path(tempfile.mkdtemp(prefix="artifact-", dir=str(module_dir)))
                            try:
                                zip_path = temp_dir / "artifact.zip"
                                client.download_artifact(artifact, zip_path)
                                install_artifact_module(zip_path, destination)
                            finally:
                                shutil.rmtree(temp_dir, ignore_errors=True)
                            new_module = {"path": str(destination), "source": "ci", "sha": remote_sha}
                        else:
                            log("CI artifact not available; falling back to local build")
                    if new_module:
                        fast_forward(repo, remote_sha, args.reset_dirty)
                    else:
                        set_state(status, status_file, "building", f"Building {MODULE_NAME} for {remote_sha[:7]} locally")
                        log(f"building {MODULE_NAME} for {remote_sha[:7]} locally")
                        fast_forward(repo, remote_sha, args.reset_dirty)
                        try:
                            build_module(repo, args.build_target, destination)
                        except Exception:
                            restore_checkout(repo, old_sha)
                            raise
                        new_module = {"path": str(destination), "source": "local", "sha": remote_sha}
                else:
                    fast_forward(repo, remote_sha, args.reset_dirty)

            staged_module_path = state.get("module_path")
            staged_module_source = state.get("module_source")
            staged_module_sha = state.get("module_sha")
            if new_module:
                staged_module_path = new_module["path"]
                staged_module_source = new_module["source"]
                staged_module_sha = new_module["sha"]
                write_module_env(module_env, staged_module_path, staged_module_source, staged_module_sha)

            set_state(status, status_file, "restarting", f"Restarting {args.service}")
            log(f"restarting {args.service}")
            try:
                restart_service(args.service, args.health_url)
            except Exception:
                if previous_env is not None:
                    atomic_write(module_env, previous_env, 0o644)
                elif module_env.exists():
                    module_env.unlink()
                if repo_changed:
                    restore_checkout(repo, old_sha)
                try:
                    restart_service(args.service, args.health_url)
                except Exception:
                    pass
                raise

            now = utc_now()
            state["deployed_sha"] = remote_sha
            state["module_path"] = staged_module_path
            state["module_source"] = staged_module_source
            state["module_sha"] = staged_module_sha
            if new_module:
                source = new_module["source"]
            else:
                source = "pull"
            state["last_update"] = {
                "sha": remote_sha,
                "short": remote_sha[:7],
                "at": now,
                "source": source,
                "files": changed_list[:20],
            }
            state.pop("failed_sha", None)
            state.pop("failed_reason", None)
            state.pop("failed_until", None)
            write_json(state_file, state)
            status["module"] = {"source": state.get("module_source") or "local", "sha": state.get("module_sha")}
            status["last_update"] = state["last_update"]
            message = f"Updated to {remote_sha[:7]} on {args.branch}"
            if new_module:
                message += f" ({new_module['source']} module)"
            set_state(status, status_file, "idle", message)
            log(message)
            if args.self_service and "poc/updater.py" in changed_list:
                log("updater source changed; exiting for service restart")
                sys.exit(0)
        except SystemExit:
            raise
        except Exception as error:
            safe_error = sanitize_text(error)
            log(f"update error: {safe_error}")
            if remote_sha and local_sha and remote_sha != local_sha:
                state["failed_sha"] = remote_sha
                state["failed_reason"] = safe_error
                state["failed_until"] = time.time() + args.failure_cooldown
                write_json(state_file, state)
            status["checked_at"] = utc_now()
            set_state(status, status_file, "error", f"Update failed: {safe_error}", error=safe_error)
        time.sleep(args.interval)


if __name__ == "__main__":
    main()
