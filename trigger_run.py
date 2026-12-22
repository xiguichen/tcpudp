#!/usr/bin/env python3
"""
Trigger a GitHub Actions run by pushing a trigger file to the 'run' branch,
then poll via git fetch until the Action completes and commits cloudflare info.

The GitHub Action (run.yml) triggers on any push to 'run' that modifies
trigger/*. When it finishes, it commits an "Auto-update" with the cloudflare
tunnel scripts.

This script uses ONLY git — no API access needed (works through firewalls
and restrictive networks where git operations succeed but GitHub API calls
might be blocked).

Supports Linux, macOS, and Windows.
On Windows, DNS pinning (modifying the hosts file) requires running as
Administrator; otherwise the script will print the line to add manually.

Usage:
    python trigger_run.py [--timeout SECONDS] [--no-wait] [--check-region]

    --check-region  Retry when the GitHub runner lands in a known-bad region.
                    Off by default: any runner region is accepted.

The script re-triggers (up to MAX_RETRIES times) when the Action does not
publish an Auto-update commit before the timeout, so a failed or hung run
does not wedge the caller.

After completion:
    ./run_github.py         # Linux/macOS
    python run_github.py    # Windows
"""

import argparse
import ctypes
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone

# --------------------------------------------------------------------------- #
# Platform / constants
# --------------------------------------------------------------------------- #
PLATFORM   = platform.system()          # "Linux", "Darwin", "Windows", ...
IS_WINDOWS = PLATFORM == "Windows"
IS_MACOS   = PLATFORM == "Darwin"

HOSTS_FILE = (
    os.path.join(
        os.environ.get("SystemRoot", r"C:\Windows"),
        "System32", "drivers", "etc", "hosts",
    )
    if IS_WINDOWS else "/etc/hosts"
)

BAD_REGIONS   = {"Virginia"}  # only used when --check-region is passed
MAX_RETRIES   = 5
POLL_INTERVAL = 10

CANDIDATE_IPS    = ["162.159.38.209", "104.17.213.97"]
PING_COUNT       = 5
PING_TIMEOUT_SEC = 2

ENCRYPTION_KEY_ENV = "TCP_UDP_ENCRYPTION_KEY"
GENERATE_KEY_SCRIPT = os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "generate_encryption_key.py"
)


# --------------------------------------------------------------------------- #
# Helpers
# --------------------------------------------------------------------------- #
def eprint(*args, **kwargs):
    print(*args, file=sys.stderr, **kwargs)


def run(cmd, check=True, capture=True, **kwargs):
    """Run a command. Return stdout (stripped) if capture else ''."""
    result = subprocess.run(
        cmd,
        shell=isinstance(cmd, str),
        capture_output=capture,
        text=True,
        encoding="utf-8",
        errors="replace",
        **kwargs,
    )
    if check and result.returncode != 0:
        eprint(f"ERROR: command failed ({result.returncode}): {cmd}")
        if capture and result.stderr:
            eprint(result.stderr)
        sys.exit(1)
    return result.stdout.strip() if capture else ""


def git(*args, check=True, capture=True):
    return run(["git", *args], check=check, capture=capture)


def is_admin():
    if IS_WINDOWS:
        try:
            return bool(ctypes.windll.shell32.IsUserAnAdmin())
        except Exception:
            return False
    return os.geteuid() == 0


# --------------------------------------------------------------------------- #
# Branch / trigger
# --------------------------------------------------------------------------- #
def ensure_run_branch():
    branch = git("branch", "--show-current")
    if branch != "run":
        print("=== Switching to run branch ===")
        git("checkout", "run", capture=False)


def pull_run():
    print("=== Pulling latest run branch ===")
    git("pull", "origin", "run", capture=False)


SSH_LOCAL_PORT = 2222
SSH_CONFIG_HOST = "tcpudp-runner"


def find_ssh_key():
    """Return (private_key_path, public_key_path) for an existing user key."""
    ssh_dir = os.path.join(os.path.expanduser("~"), ".ssh")
    preferred = ["id_ed25519", "id_ecdsa", "id_rsa", "id_dsa"]
    for name in preferred:
        key_path = os.path.join(ssh_dir, name)
        pub_path = key_path + ".pub"
        if os.path.isfile(key_path) and os.path.isfile(pub_path):
            return key_path, pub_path
    try:
        entries = os.listdir(ssh_dir)
    except OSError:
        return None, None
    candidates = []
    for entry in entries:
        if not entry.endswith(".pub"):
            continue
        pub_path = os.path.join(ssh_dir, entry)
        key_path = pub_path[:-4]
        if not os.path.isfile(key_path):
            continue
        if entry in ("tcpudp_runner.pub",):
            continue
        candidates.append((pub_path, key_path))
    if candidates:
        candidates.sort(key=lambda pair: os.path.getmtime(pair[0]), reverse=True)
        pub_path, key_path = candidates[0]
        return key_path, pub_path
    return None, None


def read_ssh_pubkey():
    _, pub_path = find_ssh_key()
    if not pub_path:
        return None
    try:
        with open(pub_path, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line:
                    return line
    except OSError:
        pass
    return None


def generate_encryption_key():
    """Return TCP_UDP_ENCRYPTION_KEY if set, else generate a fresh key."""
    env_key = os.environ.get(ENCRYPTION_KEY_ENV, "").strip()
    if env_key:
        return env_key
    try:
        return subprocess.check_output(
            [sys.executable, GENERATE_KEY_SCRIPT],
            text=True,
        ).strip()
    except (OSError, subprocess.CalledProcessError) as exc:
        eprint(f"ERROR: failed to generate encryption key: {exc}")
        sys.exit(1)


def create_and_push_trigger():
    timestamp    = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    trigger_path = f"trigger/{int(time.time())}"

    os.makedirs("trigger", exist_ok=True)
    pubkey = read_ssh_pubkey()
    # Shared key for the server and client. The workflow and run_github.py
    # extract it from the newest trigger file and pass it via the environment.
    encryption_key = generate_encryption_key()
    with open(trigger_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(f"trigger {timestamp}\n")
        f.write(f"encryption-key={encryption_key}\n")
        if pubkey:
            f.write(f"ssh-public-key={pubkey}\n")
        else:
            eprint("  Warning: no existing SSH public key found in ~/.ssh; SSH tunnel to runner may be unavailable.")

    print("=== Triggering GitHub run via git push ===")
    git("add", trigger_path, capture=False)
    git("commit", "-m", f"trigger: {timestamp}", capture=False)
    git("push", "origin", "run", capture=False)

    push_commit = git("rev-parse", "HEAD")
    print(f"  Trigger commit: {push_commit[:7]}")
    print(f"  Timestamp:      {timestamp}")
    return push_commit


# --------------------------------------------------------------------------- #
# Polling
# --------------------------------------------------------------------------- #
def wait_for_action(push_commit, timeout):
    print()
    print(f"=== Waiting for GitHub Action to complete (timeout: {timeout}s) ===")
    print("  polling", end="", flush=True)

    start = time.time()
    while True:
        elapsed = int(time.time() - start)
        if elapsed > timeout:
            print()
            print(f"ERROR: Timed out after {timeout}s.")
            print("The workflow may still be running. Check:")
            print("  https://github.com/xiguichen/tcpudp/actions")
            print()
            print("To fetch results when it finishes:")
            print("  git pull origin run")
            return False

        # Tolerate transient fetch failures during polling.
        subprocess.run(
            ["git", "fetch", "origin", "run"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

        remote_head = git("rev-parse", "origin/run", check=False)
        remote_msg  = git("log", "--format=%s", "-1", "origin/run", check=False)

        if remote_head and remote_head != push_commit and "Auto-update" in remote_msg:
            print()
            print("  GitHub Action completed!")
            return True

        print(".", end="", flush=True)
        time.sleep(POLL_INTERVAL)


# --------------------------------------------------------------------------- #
# Region check
# --------------------------------------------------------------------------- #
def read_region():
    path = "github_run/region.json"
    if not os.path.isfile(path):
        return None
    try:
        with open(path) as f:
            return json.load(f)
    except (json.JSONDecodeError, OSError):
        return None


def is_bad_region():
    data = read_region()
    if not data:
        return False
    region = data.get("region", "")
    if region in BAD_REGIONS:
        city    = data.get("city", "")
        country = data.get("country", "")
        print(f"  Bad region: {city}, {region}, {country} — re-triggering...")
        return True
    return False


# --------------------------------------------------------------------------- #
# Results display
# --------------------------------------------------------------------------- #
def extract_hostname():
    path = "github_run/cloudflare.sh"
    if not os.path.isfile(path):
        return "unknown"
    try:
        with open(path) as f:
            content = f.read()
    except OSError:
        return "unknown"
    m = re.search(r"\S*\.trycloudflare\.com", content)
    return m.group(0) if m else "unknown"


def find_latest_encryption_key():
    """Read the one-time encryption key from the newest numeric trigger file."""
    trigger_dir = "trigger"
    if not os.path.isdir(trigger_dir):
        return None
    entries = []
    for name in os.listdir(trigger_dir):
        if re.fullmatch(r"[0-9]+(_v2)?", name):
            entries.append(name)
    entries.sort(key=lambda name: int(name.split("_", 1)[0]), reverse=True)
    for name in entries:
        try:
            with open(os.path.join(trigger_dir, name), encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    if line.startswith("encryption-key="):
                        key = line[len("encryption-key="):]
                        if key:
                            return key
        except OSError:
            continue
    return None


def display_results():
    if not os.path.isfile("github_run/cloudflare.sh"):
        print("ERROR: github_run/cloudflare.sh not found.")
        print("The run may still be in progress or may have failed.")
        print("Check: https://github.com/xiguichen/tcpudp/actions")
        sys.exit(1)

    print()
    print("=== Cloudflare tunnel ready ===")
    print()

    hostname = extract_hostname()
    with open("github_run/cloudflare.sh") as f:
        command = f.read().strip()
    print(f"  Hostname: {hostname}")
    print(f"  Command:  {command}")
    print()

    if os.path.isfile("github_run/run_info.json"):
        with open("github_run/run_info.json") as f:
            print(f"  Run info: {f.read().strip()}")
    if os.path.isfile("github_run/region.json"):
        with open("github_run/region.json") as f:
            print(f"  Region:   {f.read().strip()}")
    if os.path.isfile("github_run/ssh_info.json"):
        with open("github_run/ssh_info.json") as f:
            print(f"  SSH info: {f.read().strip()}")

    encryption_key = os.environ.get(ENCRYPTION_KEY_ENV, "").strip() or find_latest_encryption_key()
    if encryption_key:
        print("  Encryption: enabled")
    else:
        print("  Encryption: disabled (no encryption-key in trigger files)")

    return hostname


# --------------------------------------------------------------------------- #
# DNS pinning
# --------------------------------------------------------------------------- #
def ping_avg(ip, count=PING_COUNT, timeout_sec=PING_TIMEOUT_SEC):
    """Return average RTT in ms, or None on failure. Cross-platform."""
    if IS_WINDOWS:
        # -n count ; -w timeout per reply in ms
        cmd = ["ping", "-n", str(count), "-w", str(timeout_sec * 1000), ip]
    elif IS_MACOS:
        # -c count ; -W timeout in ms (macOS-specific)
        cmd = ["ping", "-c", str(count), "-W", str(timeout_sec * 1000), ip]
    else:
        # Linux: -c count ; -W timeout in seconds
        cmd = ["ping", "-c", str(count), "-W", str(timeout_sec), ip]

    try:
        # NOTE: do NOT force encoding here — Windows ping output is in the
        # system OEM code page; forcing UTF-8 would garble Chinese "时间=".
        result = subprocess.run(
            cmd, capture_output=True, text=True,
            timeout=timeout_sec * count + 5,
        )
    except (subprocess.TimeoutExpired, FileNotFoundError):
        return None

    if IS_WINDOWS:
        # English: "Reply from X: bytes=32 time=3ms TTL=56"  (or time<1ms)
        # Chinese: "来自 X 的回复: 字节=32 时间=3ms TTL=56"
        times = re.findall(r"(?:time|时间)\s*[=<]\s*(\d+)\s*ms",
                           result.stdout, re.IGNORECASE)
        if not times:
            return None
        return sum(int(t) for t in times) / len(times)
    else:
        # Linux: "rtt min/avg/max/mdev = 1.234/5.678/9.012/0.123 ms"
        # macOS: "round-trip min/avg/max/stddev = 1.234/5.678/9.012/0.123 ms"
        m = re.search(r"(?:rtt|round-trip)[^=]*=\s*[\d.]+/([\d.]+)/",
                      result.stdout)
        return float(m.group(1)) if m else None


def hosts_has_entry(hostname):
    try:
        with open(HOSTS_FILE, encoding="utf-8", errors="replace") as f:
            for line in f:
                if hostname in line.split():
                    return True
    except OSError:
        pass
    return False


def add_to_hosts(ip, hostname):
    entry = f"{ip} {hostname}\n"

    if IS_WINDOWS:
        if not is_admin():
            eprint("  Warning: not running as Administrator.")
            eprint(f"  To pin DNS, add this line to {HOSTS_FILE} manually:")
            eprint(f"    {entry.strip()}")
            eprint("  Or re-run this script from an elevated (Admin) terminal.")
            return False
        try:
            with open(HOSTS_FILE, "a", encoding="utf-8") as f:
                f.write(entry)
            return True
        except PermissionError:
            eprint(f"  Warning: access denied to {HOSTS_FILE}.")
            eprint(f"  Add this line manually: {entry.strip()}")
            return False
        except OSError as e:
            eprint(f"  ERROR: failed to update hosts file: {e}")
            return False
    else:
        try:
            result = subprocess.run(
                ["sudo", "tee", "-a", HOSTS_FILE],
                input=entry, text=True, capture_output=True,
            )
        except FileNotFoundError:
            eprint("  Warning: 'sudo' not found.")
            eprint(f"  Add this line to {HOSTS_FILE} manually:")
            eprint(f"    {entry.strip()}")
            return False
        if result.returncode != 0:
            eprint(f"  Warning: failed to update {HOSTS_FILE}.")
            eprint(f"  Add this line manually: {entry.strip()}")
            return False
        return True


def pin_dns(tunnel_host):
    print()
    print("=== Pinning DNS for lower latency ===")
    if hosts_has_entry(tunnel_host):
        print(f"  Hosts file already has an entry for {tunnel_host}")
        return

    print(f"  Probing {len(CANDIDATE_IPS)} candidate IPs "
          f"({PING_COUNT} pings each, in parallel)...")

    with ThreadPoolExecutor(max_workers=len(CANDIDATE_IPS)) as ex:
        results = list(ex.map(ping_avg, CANDIDATE_IPS))

    paired = sorted(
        zip(CANDIDATE_IPS, results),
        key=lambda x: (x[1] is None, x[1] if x[1] is not None else 0),
    )

    for ip, rtt in paired:
        if rtt is None:
            print(f"    {ip:<16}  unreachable")
        else:
            print(f"    {ip:<16}  {rtt:.3g} ms")

    best_ip, best_rtt = paired[0]
    if best_rtt is None:
        best_ip = CANDIDATE_IPS[0]
        print(f"  Warning: all candidates unreachable, falling back to {best_ip}")

    if add_to_hosts(best_ip, tunnel_host):
        print(f"  Added {best_ip} {tunnel_host} to {HOSTS_FILE}")


def start_ssh_access_tunnel():
    """Start cloudflared access for SSH and add an ssh config entry."""
    ssh_script = "github_run/ssh.sh"
    if not os.path.isfile(ssh_script):
        print("  SSH tunnel info not found (github_run/ssh.sh); skipping SSH access setup.")
        return
    try:
        with open(ssh_script, encoding="utf-8") as f:
            command = f.read().strip()
        m = re.search(r"\S*\.trycloudflare\.com", command)
        host = m.group(0) if m else None
    except OSError:
        host = None
    if not host:
        print("  Warning: could not read SSH tunnel hostname; skipping SSH access setup.")
        return
    if shutil.which("cloudflared") is None:
        print("  Warning: cloudflared not found; skipping SSH access setup.")
        return
    key_path, _ = find_ssh_key()
    if not key_path:
        print("  Warning: no existing SSH key found in ~/.ssh; skipping SSH access setup.")
        return

    # Kill a previous cloudflared access tunnel for SSH (port 2222).
    try:
        if IS_WINDOWS:
            subprocess.run(
                ["powershell", "-NoProfile", "-Command",
                 "Get-CimInstance Win32_Process | Where-Object { "
                 "$_.Name -like 'cloudflared*' -and "
                 "$_.CommandLine -like '*localhost:2222*' } | "
                 "ForEach-Object { Stop-Process -Id $_.ProcessId -Force }"],
                capture_output=True, timeout=10,
            )
        else:
            subprocess.run(
                ["pkill", "-f",
                 f"cloudflared access tcp --url tcp://localhost:{SSH_LOCAL_PORT}"],
                capture_output=True,
            )
    except (OSError, subprocess.TimeoutExpired):
        pass

    cmd = [
        "cloudflared", "access", "tcp",
        "--url", f"tcp://localhost:{SSH_LOCAL_PORT}",
        "--hostname", host,
    ]
    log_path = os.path.join(tempfile.gettempdir(), "tcpudp-ssh-access.log")
    try:
        with open(log_path, "wb") as log_file:
            kwargs = {
                "stdin": subprocess.DEVNULL,
                "stdout": log_file,
                "stderr": subprocess.STDOUT,
            }
            if IS_WINDOWS:
                kwargs["creationflags"] = (
                    getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0) |
                    getattr(subprocess, "DETACHED_PROCESS", 0)
                )
            else:
                kwargs["start_new_session"] = True
            proc = subprocess.Popen(cmd, **kwargs)
    except OSError as exc:
        print(f"  Warning: failed to start SSH cloudflared access: {exc}")
        return

    time.sleep(2)
    if proc.poll() is not None:
        print(f"  Warning: SSH cloudflared access exited (rc={proc.returncode}); see {log_path}")
        return

    # Update ~/.ssh/config with a managed Host block.
    ssh_dir = os.path.join(os.path.expanduser("~"), ".ssh")
    config_path = os.path.join(ssh_dir, "config")
    os.makedirs(ssh_dir, exist_ok=True)
    block_start = "# >>> tcpudp github runner >>>"
    block_end = "# <<< tcpudp github runner <<<"
    try:
        lines = []
        if os.path.isfile(config_path):
            with open(config_path, encoding="utf-8", errors="replace") as f:
                lines = f.read().splitlines()
        filtered = []
        skip = False
        for line in lines:
            if line.strip() == block_start:
                skip = True
                continue
            if line.strip() == block_end:
                skip = False
                continue
            if not skip:
                filtered.append(line)
        identity = os.path.abspath(key_path).replace("\\", "/")
        known_hosts = "NUL" if IS_WINDOWS else "/dev/null"
        block = [
            block_start,
            f"Host {SSH_CONFIG_HOST}",
            "  HostName 127.0.0.1",
            f"  Port {SSH_LOCAL_PORT}",
            "  User runner",
            f'  IdentityFile "{identity}"',
            "  IdentitiesOnly yes",
            "  StrictHostKeyChecking no",
            f"  UserKnownHostsFile {known_hosts}",
            "  LogLevel ERROR",
            "  ServerAliveInterval 30",
            block_end,
        ]
        new_content = "\n".join(filtered).rstrip()
        if new_content:
            new_content += "\n\n"
        new_content += "\n".join(block) + "\n"
        with open(config_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(new_content)
        if not IS_WINDOWS:
            try:
                os.chmod(config_path, 0o600)
            except OSError:
                pass
    except OSError as exc:
        print(f"  Warning: could not update SSH config {config_path}: {exc}")

    print()
    print("=== SSH access to GitHub runner ready ===")
    print(f"  Tunnel origin: {host} -> remote tcp://localhost:22")
    print(f"  Local port:    127.0.0.1:{SSH_LOCAL_PORT}")
    print(f"  Command:       ssh {SSH_CONFIG_HOST}")


# --------------------------------------------------------------------------- #
# Main
# --------------------------------------------------------------------------- #
def main():
    if shutil.which("git") is None:
        eprint("ERROR: 'git' command not found.")
        return 1

    try:
        env_timeout = int(os.environ.get("TIMEOUT", "300"))
    except ValueError:
        env_timeout = 300

    parser = argparse.ArgumentParser(
        description="Trigger a GitHub Actions run and wait for results."
    )
    parser.add_argument(
        "--timeout", type=int, default=env_timeout,
        help=f"Polling timeout in seconds (default: {env_timeout})",
    )
    parser.add_argument(
        "--no-wait", action="store_true",
        help="Trigger the run but don't wait for completion",
    )
    parser.add_argument(
        "--check-region", action="store_true",
        help="Retry when the runner lands in a known-bad region "
             "(default: accept any region)",
    )
    args = parser.parse_args()

    ensure_run_branch()

    found = False
    for attempt in range(1, MAX_RETRIES + 1):
        if attempt > 1:
            print()
            print(f"=== Retry {attempt}/{MAX_RETRIES} ===")

        pull_run()
        push_commit = create_and_push_trigger()

        if args.no_wait:
            print()
            print("Run triggered. To fetch results later, run:")
            print("  git pull origin run")
            return 0

        if not wait_for_action(push_commit, args.timeout):
            if attempt < MAX_RETRIES:
                print()
                print(f"=== Re-triggering because the run did not complete "
                      f"(attempt {attempt}/{MAX_RETRIES}) ===")
                continue
            return 1

        print()
        print("=== Fetching cloudflare tunnel info ===")
        git("pull", "origin", "run", capture=False)

        if args.check_region and is_bad_region():
            continue

        found = True
        break

    if not found:
        print()
        print(f"ERROR: Could not get a usable run after {MAX_RETRIES} attempts "
              "(failed/timed-out runs or bad regions).")
        print("Check: https://github.com/xiguichen/tcpudp/actions")
        return 1

    hostname = display_results()

    tunnel_host = hostname
    if hostname.startswith("https://"):
        tunnel_host = hostname[len("https://"):]
    if tunnel_host and tunnel_host != "unknown":
        pin_dns(tunnel_host)

    start_ssh_access_tunnel()

    print()
    print("Next step:  ./run_github.py" if not IS_WINDOWS
          else "Next step:  python run_github.py")
    return 0


if __name__ == "__main__":
    sys.exit(main())
