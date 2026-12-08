#!/usr/bin/env bash
# =====================================================================
# run.sh - build and start the Sleeping Teaching Assistant web simulation
#
#   ./run.sh              build + run on port 8081
#   PORT=8082 ./run.sh    use another port (handy if 8081 is busy)
#   Ctrl+C                stops the server and joins every thread
# =====================================================================
set -euo pipefail

cd "$(dirname "$0")"
PORT="${PORT:-8081}"

echo "== Sleeping Teaching Assistant (Linux / POSIX) =="

for tool in gcc make; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "error: '$tool' not found."
        echo "install the build tools with:"
        echo "    sudo apt update && sudo apt install -y build-essential"
        exit 1
    fi
done

echo "Building the C backend with gcc..."
make -C backend

if command -v ss >/dev/null 2>&1 && ss -ltn 2>/dev/null | grep -q ":${PORT} "; then
    echo "error: port ${PORT} is already in use."
    echo "       stop the other process, or run: PORT=8082 ./run.sh"
    exit 1
fi

echo
echo "Dashboard : http://localhost:${PORT}"
echo "Status API: curl http://localhost:${PORT}/api/status"
echo "Press Ctrl+C to stop."
echo

exec ./backend/sleeping-ta-server "$PORT"
