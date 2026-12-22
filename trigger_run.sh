#!/usr/bin/env bash
#
# Trigger a GitHub Actions run by pushing a trigger file to the 'run' branch,
# then poll via git fetch until the Action completes and commits cloudflare info.
#
# The GitHub Action (run.yml) triggers on any push to 'run' that modifies
# trigger/*.  When it finishes, it commits an "Auto-update" with the cloudflare
# tunnel scripts.
#
# This script uses ONLY git — no API access needed (works through firewalls
# and restrictive networks where git operations succeed but GitHub API calls
# might be blocked).
#
# Usage:
#   ./trigger_run.sh [--timeout SECONDS] [--no-wait] [--check-region]
#
#   --check-region  Retry when the GitHub runner lands in a known-bad region.
#                   Off by default: any runner region is accepted.
#
# The script re-triggers (up to MAX_RETRIES times) when the Action does not
# publish an Auto-update commit before the timeout, so a failed or hung run
# does not wedge the caller.
#
# After completion:
#   ./run_github.py    # start the client in GitHub-run mode
#

set -euo pipefail

TIMEOUT=${TIMEOUT:-300}
NO_WAIT=false
CHECK_REGION=false
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --timeout) TIMEOUT="$2"; shift 2 ;;
        --no-wait) NO_WAIT=true; shift ;;
        --check-region) CHECK_REGION=true; shift ;;
        *) echo "Unknown option: $1"; exit 1 ;;
    esac
done

# ---- Locate the user's existing SSH key for the runner tunnel ----
SSH_LOCAL_PORT=2222
SSH_CONFIG_HOST="tcpudp-runner"
SSH_PRIVATE_KEY=""
SSH_PUBLIC_KEY_FILE=""
case "$(uname -s 2>/dev/null || echo unknown)" in
    MINGW*|MSYS*|CYGWIN*) SSH_KNOWN_HOSTS="NUL" ;;
    *) SSH_KNOWN_HOSTS="/dev/null" ;;
esac

find_ssh_key() {
    local ssh_dir="$HOME/.ssh"
    local name priv pub
    for name in id_ed25519 id_ecdsa id_rsa id_dsa; do
        priv="$ssh_dir/$name"
        pub="$priv.pub"
        if [ -f "$priv" ] && [ -f "$pub" ]; then
            SSH_PRIVATE_KEY="$priv"
            SSH_PUBLIC_KEY_FILE="$pub"
            return 0
        fi
    done
    for pub in "$ssh_dir"/*.pub; do
        [ -f "$pub" ] || continue
        priv="${pub%.pub}"
        [ -f "$priv" ] || continue
        case "$(basename "$pub")" in
            tcpudp_runner.pub) continue ;;
        esac
        SSH_PRIVATE_KEY="$priv"
        SSH_PUBLIC_KEY_FILE="$pub"
        return 0
    done
    return 1
}

setup_ssh_access() {
    local ssh_script="github_run/ssh.sh"
    if [ ! -f "$ssh_script" ]; then
        echo "  SSH tunnel info not found ($ssh_script); skipping SSH access setup."
        return 0
    fi
    local ssh_host
    ssh_host=$(grep -o '[^ ]*\.trycloudflare\.com' "$ssh_script" 2>/dev/null | head -1 || true)
    if [ -z "$ssh_host" ]; then
        echo "  Warning: could not read SSH tunnel hostname; skipping SSH access setup."
        return 0
    fi
    if ! command -v cloudflared >/dev/null 2>&1; then
        echo "  Warning: cloudflared not found; skipping SSH access setup."
        return 0
    fi
    find_ssh_key || true
    if [ -z "$SSH_PRIVATE_KEY" ]; then
        echo "  Warning: no existing SSH key found in ~/.ssh; skipping SSH access setup."
        return 0
    fi

    pkill -f "cloudflared access tcp --url tcp://localhost:$SSH_LOCAL_PORT" 2>/dev/null || true
    local ssh_log="${TMPDIR:-/tmp}/tcpudp-ssh-access.log"
    nohup cloudflared access tcp --url "tcp://localhost:$SSH_LOCAL_PORT" \
        --hostname "$ssh_host" > "$ssh_log" 2>&1 </dev/null &
    local ssh_pid=$!
    sleep 2
    if ! kill -0 "$ssh_pid" 2>/dev/null; then
        echo "  Warning: SSH cloudflared access exited; see $ssh_log"
        return 0
    fi

    local ssh_config="$HOME/.ssh/config"
    local tmp_config
    mkdir -p "$HOME/.ssh"
    chmod 700 "$HOME/.ssh" 2>/dev/null || true
    touch "$ssh_config"
    tmp_config=$(mktemp)
    awk '
        /^# >>> tcpudp github runner >>>/ { skip=1; next }
        /^# <<< tcpudp github runner <<</ { skip=0; next }
        !skip { print }
    ' "$ssh_config" > "$tmp_config" 2>/dev/null || true
    {
        if [ -s "$tmp_config" ]; then
            cat "$tmp_config"
            printf '\n'
        fi
        printf '# >>> tcpudp github runner >>>\n'
        printf 'Host %s\n' "$SSH_CONFIG_HOST"
        printf '  HostName 127.0.0.1\n'
        printf '  Port %s\n' "$SSH_LOCAL_PORT"
        printf '  User runner\n'
        printf '  IdentityFile "%s"\n' "$SSH_PRIVATE_KEY"
        printf '  IdentitiesOnly yes\n'
        printf '  StrictHostKeyChecking no\n'
        printf '  UserKnownHostsFile %s\n' "$SSH_KNOWN_HOSTS"
        printf '  LogLevel ERROR\n'
        printf '  ServerAliveInterval 30\n'
        printf '# <<< tcpudp github runner <<<\n'
    } > "$ssh_config"
    rm -f "$tmp_config"
    chmod 600 "$ssh_config" 2>/dev/null || true

    echo ""
    echo "=== SSH access to GitHub runner ready ==="
    echo "  Tunnel origin: $ssh_host -> remote tcp://localhost:22"
    echo "  Local port:    127.0.0.1:$SSH_LOCAL_PORT"
    echo "  Command:       ssh $SSH_CONFIG_HOST"
}

# ---- Ensure we are on the run branch ----
CURRENT_BRANCH=$(git branch --show-current)
if [ "$CURRENT_BRANCH" != "run" ]; then
    echo "=== Switching to run branch ==="
    git checkout run
fi

MAX_RETRIES=5
ATTEMPT=0
FOUND=false

while [ $ATTEMPT -lt $MAX_RETRIES ]; do
    ATTEMPT=$((ATTEMPT + 1))
    [ $ATTEMPT -gt 1 ] && echo "" && echo "=== Retry $ATTEMPT/$MAX_RETRIES ==="

    # Pull to avoid push conflicts with any previous Auto-update commits
    echo "=== Pulling latest run branch ==="
    git pull origin run

    # Record the commit that WE are about to push (the trigger commit).
    # After the Action runs, it will push an "Auto-update" commit on top of this.
    TRIGGER_COMMIT_FILE="/tmp/tcpudp_trigger_commit.txt"
    PUSH_COMMIT=$(git rev-parse HEAD)

    # ---- Create and push the trigger ----
    TIMESTAMP="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    TRIGGER_FILE="trigger/$(date +%s)"

    # Shared key for the server and client. Use TCP_UDP_ENCRYPTION_KEY when it
    # is already set, otherwise generate a fresh one with the key script.
    if [ -n "${TCP_UDP_ENCRYPTION_KEY:-}" ]; then
        ENCRYPTION_KEY="$TCP_UDP_ENCRYPTION_KEY"
    elif command -v python3 >/dev/null 2>&1; then
        ENCRYPTION_KEY=$(python3 "$SCRIPT_DIR/generate_encryption_key.py")
    elif command -v python >/dev/null 2>&1; then
        ENCRYPTION_KEY=$(python "$SCRIPT_DIR/generate_encryption_key.py")
    elif command -v openssl >/dev/null 2>&1; then
        ENCRYPTION_KEY=$(openssl rand -hex 32)
    else
        ENCRYPTION_KEY=$(od -An -N32 -tx1 /dev/urandom | tr -d ' \n')
    fi

    mkdir -p trigger
    find_ssh_key || true
    {
        echo "trigger $TIMESTAMP"
        printf 'encryption-key=%s\n' "$ENCRYPTION_KEY"
        if [ -n "$SSH_PUBLIC_KEY_FILE" ] && [ -f "$SSH_PUBLIC_KEY_FILE" ]; then
            printf 'ssh-public-key=%s\n' "$(head -n 1 "$SSH_PUBLIC_KEY_FILE")"
        else
            echo "  Warning: no existing SSH public key found in ~/.ssh; SSH tunnel to runner may be unavailable." >&2
        fi
    } > "$TRIGGER_FILE"

    echo "=== Triggering GitHub run via git push ==="
    git add "$TRIGGER_FILE"
    git commit -m "trigger: $TIMESTAMP"
    git push origin run

    # Record the commit we just pushed (this is what the Auto-update builds on)
    PUSH_COMMIT=$(git rev-parse HEAD)
    echo "$PUSH_COMMIT" > "$TRIGGER_COMMIT_FILE"
    echo "  Trigger commit: ${PUSH_COMMIT:0:7}"
    echo "  Timestamp:      $TIMESTAMP"

    if $NO_WAIT; then
        echo ""
        echo "Run triggered. To fetch results later, run:"
        echo "  git pull origin run"
        exit 0
    fi

    # ---- Poll via git fetch until the Auto-update commit appears ----
    echo ""
    echo "=== Waiting for GitHub Action to complete (timeout: ${TIMEOUT}s) ==="
    echo -n "  polling"

    START_TIME=$(date +%s)
    POLL_INTERVAL=10
    RUN_COMPLETED=false

    while true; do
        ELAPSED=$(($(date +%s) - START_TIME))
        if [ "$ELAPSED" -gt "$TIMEOUT" ]; then
            echo ""
            echo "ERROR: Timed out after ${TIMEOUT}s. The workflow failed or hung."
            break
        fi

        git fetch origin run 2>/dev/null
        REMOTE_HEAD=$(git rev-parse origin/run)
        REMOTE_MSG=$(git log --format=%s -1 origin/run)

        # The Action is done when origin/run has moved past our trigger commit
        # AND the top commit is an "Auto-update" from the Action.
        if [ "$REMOTE_HEAD" != "$PUSH_COMMIT" ] && echo "$REMOTE_MSG" | grep -q "Auto-update"; then
            echo ""
            echo "  GitHub Action completed!"
            RUN_COMPLETED=true
            break
        fi

        echo -n "."
        sleep "$POLL_INTERVAL"
    done

    if ! $RUN_COMPLETED; then
        echo "  Re-triggering because the run did not complete (attempt $ATTEMPT/$MAX_RETRIES)..."
        continue
    fi

    # ---- Pull the results ----
    echo ""
    echo "=== Fetching cloudflare tunnel info ==="
    git pull origin run

    # ---- Optionally reject known-bad regions ----
    # Region retry is opt-in: most of the time any runner region is usable,
    # and re-triggering just adds delay.
    if $CHECK_REGION; then
        IS_BAD=false
        if [ -f github_run/region.json ]; then
            REGION=$(grep -o '"region"[[:space:]]*:[[:space:]]*"[^"]*"' github_run/region.json 2>/dev/null | sed 's/.*"\([^"]*\)"$/\1/' || true)
            CITY=$(grep -o '"city"[[:space:]]*:[[:space:]]*"[^"]*"' github_run/region.json 2>/dev/null | sed 's/.*"\([^"]*\)"$/\1/' || true)
            COUNTRY=$(grep -o '"country"[[:space:]]*:[[:space:]]*"[^"]*"' github_run/region.json 2>/dev/null | sed 's/.*"\([^"]*\)"$/\1/' || true)

            BAD_REGIONS=("Virginia")
            for bad in "${BAD_REGIONS[@]}"; do
                if [ "$REGION" = "$bad" ]; then
                    IS_BAD=true
                    break
                fi
            done
        fi

        if $IS_BAD; then
            echo "  Bad region: $CITY, $REGION, $COUNTRY — re-triggering (attempt $ATTEMPT/$MAX_RETRIES)..."
            continue
        fi
    fi

    FOUND=true
    break
done

if ! $FOUND; then
    echo ""
    echo "ERROR: Could not get a usable run after $MAX_RETRIES attempts (failed/timed-out runs or bad regions)."
    echo "Check: https://github.com/xiguichen/tcpudp/actions"
    exit 1
fi

# ---- Display results ----
if [ -f github_run/cloudflare.sh ]; then
    echo ""
    echo "=== Cloudflare tunnel ready ==="
    echo ""
    HOSTNAME=$(grep -o '[^ ]*\.trycloudflare\.com' github_run/cloudflare.sh 2>/dev/null || echo "unknown")
    echo "  Hostname: $HOSTNAME"
    echo "  Command:  $(cat github_run/cloudflare.sh)"
    echo ""
    if [ -f github_run/run_info.json ]; then
        echo "  Run info: $(cat github_run/run_info.json)"
    fi
    if [ -f github_run/region.json ]; then
        echo "  Region:   $(cat github_run/region.json)"
    fi

    # Pin tunnel hostname to a known-good Cloudflare edge IP so the client
    # can avoid unreachable IPs returned by DNS (e.g. 221.228.32.13 in China).
    # We probe multiple candidate IPs in parallel, then pick the one with the
    # lowest average RTT.
    TUNNEL_HOST="${HOSTNAME#https://}"
    if [ -n "$TUNNEL_HOST" ] && [ "$TUNNEL_HOST" != "unknown" ]; then
        echo ""
        echo "=== Pinning DNS for lower latency ==="
        if grep -q " $TUNNEL_HOST\$" /etc/hosts 2>/dev/null; then
            echo "  /etc/hosts already has an entry for $TUNNEL_HOST"
        else
            CANDIDATE_IPS=("162.159.38.209" "104.17.213.97")
            PING_COUNT=5
            PING_TIMEOUT_SEC=2

            echo "  Probing ${#CANDIDATE_IPS[@]} candidate IPs (${PING_COUNT} pings each, in parallel)..."

            tmpdir=$(mktemp -d)
            i=0
            for ip in "${CANDIDATE_IPS[@]}"; do
                (
                    avg=$(ping -c "$PING_COUNT" -W $((PING_TIMEOUT_SEC * 1000)) "$ip" 2>/dev/null \
                        | awk -F' = ' '/^round-trip/{split($2,a,"/"); print a[2]}')
                    if [ -n "$avg" ]; then
                        echo "$avg $ip"
                    else
                        echo "999999 $ip unreachable"
                    fi
                ) > "$tmpdir/$i" &
                i=$((i + 1))
            done
            wait

            # Show results (sorted by RTT, best first)
            while read -r rtt ip label; do
                if [ "$label" = "unreachable" ]; then
                    printf "    %-16s  unreachable\n" "$ip"
                else
                    printf "    %-16s  %s ms\n" "$ip" "$rtt"
                fi
            done < <(sort -n "$tmpdir"/* 2>/dev/null)

            # Pick the reachable IP with lowest average RTT
            BEST_INFO=$(sort -n "$tmpdir"/* 2>/dev/null | head -1)
            BEST_IP=$(echo "$BEST_INFO" | awk '{print $2}')
            if echo "$BEST_INFO" | grep -q 'unreachable'; then
                BEST_IP="${CANDIDATE_IPS[0]}"
                echo "  Warning: all candidates unreachable, falling back to $BEST_IP"
            fi
            rm -rf "$tmpdir"

            echo "$BEST_IP $TUNNEL_HOST" | sudo tee -a /etc/hosts > /dev/null
            echo "  Added $BEST_IP $TUNNEL_HOST to /etc/hosts"
        fi
    fi

    setup_ssh_access

    echo ""
    echo "Next step:  ./run_github.py"
else
    echo "ERROR: github_run/cloudflare.sh not found."
    echo "The run may still be in progress or may have failed."
    echo "Check: https://github.com/xiguichen/tcpudp/actions"
    exit 1
fi
