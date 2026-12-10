#!/bin/sh
set -eu
cd "$(dirname "$0")"
mode=${1:-build}
case "$mode" in
    build|test|sanitize|harden) ;;
    *) echo 'usage: ./build.sh [build|test|sanitize|harden]' >&2; exit 2 ;;
esac
mkdir -p build
cc_bin=${CC:-cc}
set -- -std=c17 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wpedantic -Werror -g
suffix=
if [ "$mode" = sanitize ]; then
    set -- "$@" -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -fno-pie -no-pie
    suffix=-sanitize
else
    set -- "$@" -O2
fi
output=build/svcguardd$suffix
core=build/lifecycle$suffix.o
"$cc_bin" "$@" -c src/core/lifecycle.c -o "$core"
build_daemon() {
    target=$1
    shift
    "$cc_bin" "$@" src/config/config.c src/daemon/main.c src/linux/runtime.c \
        src/linux/child.c src/linux/reactor.c src/linux/operator.c src/protocol/control.c src/core/events.c \
        src/core/watchdog.c src/protocol/health.c "$core" -o "$target"
}
build_daemon "$output" "$@"
cli=build/svcctl$suffix
"$cc_bin" "$@" src/ctl/main.c src/protocol/control.c src/linux/runtime.c src/config/config.c -o "$cli"
sensor=build/sensor-worker$suffix
"$cc_bin" "$@" src/worker/sensor.c src/protocol/health.c -o "$sensor"
if [ "$mode" != build ]; then
    unit=build/test_lifecycle$suffix
    "$cc_bin" "$@" tests/unit/test_lifecycle.c "$core" -o "$unit"
    "$unit"
    health_unit=build/test_watchdog$suffix
    "$cc_bin" "$@" tests/unit/test_watchdog.c src/core/watchdog.c src/protocol/health.c -o "$health_unit"
    "$health_unit"
    python3 tests/integration/test_config.py "$output"
    # Keep the observed worker free of instrumentation that installs signal handlers.
    "$cc_bin" -std=c17 -O2 -Wall -Wextra -Wpedantic -Werror tests/fixtures/worker.c -o build/test_worker
    build_daemon "build/test_fault_daemon$suffix" "$@" tests/fixtures/faults.c \
        -Wl,--wrap=fork,--wrap=socketpair,--wrap=pipe2,--wrap=epoll_ctl,--wrap=epoll_wait,--wrap=syscall,--wrap=getsockopt,--wrap=send,--wrap=accept4,--wrap=waitpid,--wrap=unlinkat,--wrap=read
    if [ "$mode" = harden ]; then export SVCGUARD_STRESS_ROUNDS=64; fi
    python3 tests/integration/test_process.py "$output" build/test_worker "build/test_fault_daemon$suffix"
    python3 tests/integration/test_control.py "$output" "$cli" build/test_worker "build/test_fault_daemon$suffix"
    python3 tests/integration/test_health.py "$output" "$sensor" "build/test_fault_daemon$suffix"
    python3 tests/integration/test_recovery.py "$output" "$cli" build/test_worker "build/test_fault_daemon$suffix" "$sensor"
    if [ "$mode" = harden ]; then python3 tests/integration/test_soak.py; fi
fi
