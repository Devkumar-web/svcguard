"""Foreground worker controlled by a private datagram socket in each integration test."""
import array
import json
import os
import socket
import sys
import time


def main():
    mode, base = sys.argv[1:]
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as control:
        control.bind(f"{base}.{os.getpid()}")
        if mode == "echo":
            while True:
                message, peer = control.recvfrom(256)
                control.sendto(message, peer)
        with socket.socket(fileno=3) as health:
            if mode == "ready_exit":
                health.send(f"V1 READY {time.monotonic_ns()}".encode())
                return
            while True:
                message, peer = control.recvfrom(256)
                if message == b"inspect":
                    description = dict(env=os.environ.get("SVCGUARD_HEALTH_FD"),
                                       type=health.type, nonblock=not os.get_blocking(3),
                                       fds=sorted(fd for fd in os.listdir("/proc/self/fd")
                                                  if os.path.exists("/proc/self/fd/"+fd)))
                    control.sendto(json.dumps(description).encode(), peer)
                    continue
                if message == b"copy":
                    control.sendmsg([b"fd"], [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                                               array.array("i", [3]))], 0, peer)
                    continue
                if message in (b"exit_ready", b"exit_bad"):
                    frame = f"V1 READY {time.monotonic_ns()}".encode() if message == b"exit_ready" else b"bad"
                    health.send(frame)
                    return
                if message == b"close":
                    health.close()
                elif message == b"flood":
                    sample = f"V1 READY {time.monotonic_ns()}".encode()
                    for _ in range(128):
                        try:
                            health.send(sample)
                        except BlockingIOError:
                            break
                elif message == b"ancillary":
                    health.sendmsg([f"V1 READY {time.monotonic_ns()}".encode()],
                                   [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i",[0]))])
                else:
                    health.send(message)
                control.sendto(b"ok", peer)


if __name__ == "__main__":
    main()
