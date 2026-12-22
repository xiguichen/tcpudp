#!/usr/bin/env python3
"""Start the tcpudp client in GitHub-run mode (cross-platform).

Saves the current run/config.json, switches to the cloudflared tunnel
(127.0.0.1:7001), starts cloudflared access, and runs the client with the
encryption key from TCP_UDP_ENCRYPTION_KEY or the newest trigger file. The
previous config is restored on exit so vpn2 mode is unharmed.

Usage:
    Linux/macOS:  ./run_github.py
    Windows:      python run_github.py

Prerequisites:
    - trigger_run.py has completed successfully
    - cloudflared is installed (brew install cloudflared / apt install cloudflared)
    - udp_client is built: python run.py
"""

import ctypes
import json
import os
import platform
import re
import shutil
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
RUN_DIR = SCRIPT_DIR / "run"
CONFIG_FILE = RUN_DIR / "config.json"
CONFIG_BACKUP = RUN_DIR / "config.json.vpn2.bak"
TRIGGER_DIR = SCRIPT_DIR / "trigger"
CLOUDFLARE_SH = SCRIPT_DIR / "github_run" / "cloudflare.sh"
CLOUDFLARE_BAT = SCRIPT_DIR / "github_run" / "cloudflare.bat"

IS_WINDOWS = platform.system() == "Windows"
GITHUB_UDP_PORT = 5002
CLIENT_NAME = "udp_client.exe" if IS_WINDOWS else "udp_client"
HOSTS_FILE = (
    Path(os.environ.get("SystemRoot", r"C:\Windows"))
    / "System32"
    / "drivers"
    / "etc"
    / "hosts"
    if IS_WINDOWS
    else Path("/etc/hosts")
)
BLOCKED_EDGE_IP = "221.228.32.13"


def eprint(*args, **kwargs):
    print(*args, file=sys.stderr, **kwargs)


def is_admin():
    if IS_WINDOWS:
        try:
            return bool(ctypes.windll.shell32.IsUserAnAdmin())
        except Exception:
            return False
    return os.geteuid() == 0


# --------------------------------------------------------------------------- #
# Trigger file / encryption key / tunnel info
# --------------------------------------------------------------------------- #
def find_latest_encryption_key():
    """Read the one-time encryption key from the newest numeric trigger file."""
    if not TRIGGER_DIR.is_dir():
        return None

    entries = [
        path
        for path in TRIGGER_DIR.iterdir()
        if path.is_file() and re.fullmatch(r"[0-9]+(_v2)?", path.name)
    ]
    entries.sort(key=lambda path: int(path.name.split("_", 1)[0]), reverse=True)

    for path in entries:
        try:
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError:
            continue
        for line in lines:
            line = line.strip()
            if line.startswith("encryption-key="):
                key = line[len("encryption-key="):]
                if key:
                    return key
    return None


def select_cloudflare_script():
    candidates = (
        [CLOUDFLARE_BAT, CLOUDFLARE_SH]
        if IS_WINDOWS
        else [CLOUDFLARE_SH, CLOUDFLARE_BAT]
    )
    for path in candidates:
        if path.is_file():
            return path
    return None


def read_tunnel_command(path):
    """Return (hostname, url) parsed from the committed cloudflare command file."""
    try:
        content = path.read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        return None

    host_match = re.search(r"[A-Za-z0-9.-]+\.trycloudflare\.com", content)
    if not host_match:
        return None

    url_match = re.search(r"--url\s+[\"']?([^\s\"']+)", content)
    url = url_match.group(1) if url_match else "tcp://localhost:7001"
    return host_match.group(0), url


def pull_run_branch():
    print("=== Pulling latest tunnel info ===")
    try:
        result = subprocess.run(
            ["git", "pull", "origin", "run"],
            cwd=str(SCRIPT_DIR),
            check=False,
        )
    except OSError as exc:
        eprint(f"ERROR: failed to run git: {exc}")
        return False
    if result.returncode != 0:
        eprint(f"ERROR: git pull origin run failed ({result.returncode}).")
        return False
    return True


# --------------------------------------------------------------------------- #
# DNS pinning
# --------------------------------------------------------------------------- #
def hosts_has_usable_entry(hostname):
    try:
        with open(HOSTS_FILE, encoding="utf-8", errors="replace") as f:
            for line in f:
                fields = line.split()
                if len(fields) >= 2 and hostname in fields[1:]:
                    if fields[0] != BLOCKED_EDGE_IP:
                        return True
    except OSError:
        pass
    return False


def resolve_tunnel_ip(hostname):
    dig = shutil.which("dig")
    if dig:
        try:
            result = subprocess.run(
                [dig, "+short", hostname],
                capture_output=True,
                text=True,
                timeout=10,
            )
            for line in result.stdout.splitlines():
                ip = line.strip()
                if re.fullmatch(r"(?:\d{1,3}\.){3}\d{1,3}", ip) and ip != BLOCKED_EDGE_IP:
                    return ip
        except (OSError, subprocess.TimeoutExpired):
            pass

    try:
        infos = socket.getaddrinfo(hostname, 80, socket.AF_INET, socket.SOCK_STREAM)
    except OSError:
        return None
    for info in infos:
        ip = info[4][0]
        if ip != BLOCKED_EDGE_IP:
            return ip
    return None


def add_to_hosts(entry):
    if IS_WINDOWS:
        if not is_admin():
            eprint("  Warning: not running as Administrator.")
            eprint(f"  To pin DNS, add this line to {HOSTS_FILE} manually:")
            eprint(f"    {entry}")
            return False
        try:
            with open(HOSTS_FILE, "a", encoding="utf-8") as f:
                f.write(entry + "\n")
            return True
        except OSError as exc:
            eprint(f"  Warning: failed to update {HOSTS_FILE}: {exc}")
            eprint(f"  Add this line manually: {entry}")
            return False

    if is_admin():
        try:
            with open(HOSTS_FILE, "a", encoding="utf-8") as f:
                f.write(entry + "\n")
            return True
        except OSError:
            pass

    try:
        result = subprocess.run(
            ["sudo", "tee", "-a", str(HOSTS_FILE)],
            input=entry + "\n",
            text=True,
            stdout=subprocess.DEVNULL,
            check=False,
        )
    except OSError:
        eprint("  Warning: 'sudo' not found.")
        eprint(f"  Add this line to {HOSTS_FILE} manually:")
        eprint(f"    {entry}")
        return False
    if result.returncode != 0:
        eprint(f"  Warning: failed to update {HOSTS_FILE}.")
        eprint(f"  Add this line manually: {entry}")
        return False
    return True


def remove_from_hosts(entry):
    try:
        with open(HOSTS_FILE, encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
    except OSError:
        return

    kept = [line for line in lines if line.strip() != entry]
    if len(kept) == len(lines):
        return
    content = "\n".join(kept) + ("\n" if kept else "")

    if IS_WINDOWS:
        if not is_admin():
            eprint(f"  Warning: remove this line from {HOSTS_FILE}: {entry}")
            return
        try:
            with open(HOSTS_FILE, "w", encoding="utf-8", newline="\n") as f:
                f.write(content)
        except OSError as exc:
            eprint(f"  Warning: failed to update {HOSTS_FILE}: {exc}")
        return

    if is_admin():
        try:
            with open(HOSTS_FILE, "w", encoding="utf-8", newline="\n") as f:
                f.write(content)
            return
        except OSError:
            pass

    try:
        subprocess.run(
            ["sudo", "tee", str(HOSTS_FILE)],
            input=content,
            text=True,
            stdout=subprocess.DEVNULL,
            check=False,
        )
    except OSError:
        eprint(f"  Warning: failed to remove hosts entry for {entry}")


def pin_dns(hostname):
    """Pin the tunnel hostname to a usable edge IP. Return the hosts line added."""
    print()
    print("=== Pinning DNS for lower latency ===")
    if hosts_has_usable_entry(hostname):
        print(f"  Hosts file already has an entry for {hostname}")
        return None

    ip = resolve_tunnel_ip(hostname)
    if not ip:
        print(f"  Warning: could not resolve {hostname}; skipping hosts pin")
        return None

    entry = f"{ip} {hostname}"
    print(f"  Pinning {hostname} -> {ip} in {HOSTS_FILE}")
    if add_to_hosts(entry):
        return entry
    return None


# --------------------------------------------------------------------------- #
# Local process/config helpers
# --------------------------------------------------------------------------- #
def kill_stale_client():
    """Best-effort stop of a previous client still bound to the GitHub-run port."""
    if IS_WINDOWS:
        try:
            result = subprocess.run(
                ["netstat", "-ano", "-p", "UDP"],
                capture_output=True,
                text=True,
                timeout=10,
            )
        except (OSError, subprocess.TimeoutExpired):
            return
        pids = set()
        suffix = f":{GITHUB_UDP_PORT}"
        for line in result.stdout.splitlines():
            fields = line.split()
            if len(fields) < 4 or fields[0].upper() != "UDP":
                continue
            if fields[1].endswith(suffix) and fields[-1].isdigit():
                pid = int(fields[-1])
                if pid != os.getpid():
                    pids.add(pid)
        for pid in pids:
            try:
                subprocess.run(
                    ["taskkill", "/PID", str(pid), "/F"],
                    capture_output=True,
                    timeout=10,
                )
                print(f"Killed stale process on UDP port {GITHUB_UDP_PORT}")
            except (OSError, subprocess.TimeoutExpired):
                pass
        return

    lsof = shutil.which("lsof")
    if not lsof:
        return
    try:
        result = subprocess.run(
            [lsof, "-i", f":{GITHUB_UDP_PORT}", "-t"],
            capture_output=True,
            text=True,
            timeout=10,
        )
    except (OSError, subprocess.TimeoutExpired):
        return
    for field in result.stdout.split():
        if not field.isdigit():
            continue
        try:
            os.kill(int(field), signal.SIGTERM)
            print(f"Killed stale process on UDP port {GITHUB_UDP_PORT}")
        except (OSError, ValueError):
            pass


def backup_and_write_config():
    if CONFIG_FILE.is_file():
        shutil.copy2(CONFIG_FILE, CONFIG_BACKUP)
        print(f"Backed up existing config to {CONFIG_BACKUP}")

    RUN_DIR.mkdir(parents=True, exist_ok=True)
    config = {
        "localHostUdpPort": GITHUB_UDP_PORT,
        "peerTcpPort": 7001,
        "peerAddress": "127.0.0.1",
        "clientId": 4,
    }
    CONFIG_FILE.write_text(json.dumps(config, indent=2) + "\n", encoding="utf-8")
    print(f"Config set for GitHub run mode (127.0.0.1:7001, UDP:{GITHUB_UDP_PORT})")


def restore_config():
    if CONFIG_BACKUP.is_file():
        shutil.move(str(CONFIG_BACKUP), str(CONFIG_FILE))
        print("Restored vpn2 config.")


def start_tunnel(hostname, url):
    cmd = [
        "cloudflared",
        "access",
        "tcp",
        "--url",
        url,
        "--hostname",
        hostname,
    ]
    print()
    print("=== Starting cloudflared access tunnel ===")
    print(f"  Command: {' '.join(cmd)}")
    kwargs = {"stdin": subprocess.DEVNULL}
    if IS_WINDOWS:
        kwargs["creationflags"] = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
    else:
        kwargs["start_new_session"] = True
    try:
        proc = subprocess.Popen(cmd, cwd=str(SCRIPT_DIR), **kwargs)
    except OSError as exc:
        eprint(f"ERROR: failed to start cloudflared: {exc}")
        return None

    print(f"  Cloudflared PID: {proc.pid}")
    time.sleep(3)
    if proc.poll() is not None:
        eprint("ERROR: cloudflared failed to start. Check the output above.")
        return None
    print("  Tunnel established.")
    return proc


def stop_process(proc):
    if proc is None or proc.poll() is not None:
        return
    try:
        proc.terminate()
        proc.wait(timeout=3)
    except (OSError, subprocess.TimeoutExpired):
        try:
            proc.kill()
            proc.wait(timeout=3)
        except (OSError, subprocess.TimeoutExpired):
            pass


def run_client(key):
    client_path = RUN_DIR / CLIENT_NAME
    cmd = [str(client_path)]
    env = os.environ.copy()
    if key:
        env["TCP_UDP_ENCRYPTION_KEY"] = key

    print()
    print("=== Starting udp_client ===")
    print("  (Press Ctrl+C to stop)")
    try:
        result = subprocess.run(cmd, cwd=str(RUN_DIR), check=False, env=env)
    except KeyboardInterrupt:
        return 0
    except OSError as exc:
        eprint(f"ERROR: failed to start udp_client: {exc}")
        return 1
    if result.returncode != 0:
        eprint(f"Client exited with error: {result.returncode}")
    return result.returncode


# --------------------------------------------------------------------------- #
# Main
# --------------------------------------------------------------------------- #
def main():
    if shutil.which("git") is None:
        eprint("ERROR: 'git' command not found.")
        return 1

    client_path = RUN_DIR / CLIENT_NAME
    if not client_path.is_file():
        eprint(f"ERROR: {CLIENT_NAME} not found in {RUN_DIR}")
        eprint("Run 'python run.py' first to build/copy the client.")
        return 1

    if shutil.which("cloudflared") is None:
        eprint("ERROR: cloudflared not found in PATH.")
        eprint("Install: brew install cloudflared  (or apt install cloudflared)")
        return 1

    if not pull_run_branch():
        return 1

    cloudflare_script = select_cloudflare_script()
    if cloudflare_script is None:
        eprint("ERROR: github_run/cloudflare.sh (or cloudflare.bat) not found.")
        eprint("Run 'python trigger_run.py' first to get the GitHub tunnel info.")
        return 1

    tunnel_info = read_tunnel_command(cloudflare_script)
    if tunnel_info is None:
        eprint(f"ERROR: could not read tunnel hostname from {cloudflare_script}")
        return 1
    tunnel_host, tunnel_url = tunnel_info

    env_key = os.environ.get("TCP_UDP_ENCRYPTION_KEY", "").strip()
    encryption_key = env_key or find_latest_encryption_key()
    if encryption_key:
        source = "environment" if env_key else "trigger file"
        print(f"End-to-end encryption enabled (key loaded from {source})")
    else:
        print("WARNING: no TCP_UDP_ENCRYPTION_KEY or trigger-file key found; running without encryption")

    cloudflared_proc = None
    hosts_entry = None
    exit_code = 0

    try:
        hosts_entry = pin_dns(tunnel_host)

        backup_and_write_config()
        kill_stale_client()

        cloudflared_proc = start_tunnel(tunnel_host, tunnel_url)
        if cloudflared_proc is None:
            exit_code = 1
        else:
            exit_code = run_client(encryption_key)
    except KeyboardInterrupt:
        exit_code = 0
    except OSError as exc:
        eprint(f"ERROR: {exc}")
        exit_code = 1
    finally:
        print()
        print("=== Cleaning up ===")
        stop_process(cloudflared_proc)
        if hosts_entry:
            remove_from_hosts(hosts_entry)
        restore_config()

    return exit_code


if __name__ == "__main__":
    sys.exit(main())
