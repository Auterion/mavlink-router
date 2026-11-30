#!/usr/bin/python3

import argparse
import os
import socket
import subprocess
import sys
import tempfile
import time

from pymavlink.dialects.v20 import common as mavlink2

TCP_PORT = 15790
UDP_PORT = 15800
CONFIGURED = "[TcpServer]\nCoalesceBytes = 5000\nCoalesceMs = 10000\nCoalesceNoDelay = 76\n"


def command_long():
    return mavlink2.MAVLink_command_long_message(0, 0, 31010, 0, 0, 0, 0, 0, 0, 0, 0)


class Client:
    def __init__(self, compid):
        self.sock = socket.create_connection(("127.0.0.1", TCP_PORT))
        self.mav = mavlink2.MAVLink(None, srcSystem=1, srcComponent=compid)

    def send_command(self):
        self.sock.send(command_long().pack(self.mav))

    def received(self, timeout=1.0):
        """Types of all messages that arrive within timeout."""
        types = set()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.sock.settimeout(deadline - time.monotonic())
            try:
                data = self.sock.recv(4096)
            except socket.timeout:
                break
            types.update(msg.get_type() for msg in self.mav.parse_buffer(data) or [])
        return types


class Sender:
    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.connect(("127.0.0.1", UDP_PORT))
        self.mav = mavlink2.MAVLink(None, srcSystem=1, srcComponent=1)

    def send_heartbeat(self):
        self.sock.send(mavlink2.MAVLink_heartbeat_message(6, 8, 0, 0, 0, 3).pack(self.mav))

    def send_command(self):
        self.sock.send(command_long().pack(self.mav))


def start_router(binary, tmp, main_conf, dropin_conf=None):
    conf_dir = os.path.join(tmp, "config.d")
    os.mkdir(conf_dir)
    conf = os.path.join(tmp, "main.conf")
    with open(conf, "w") as f:
        f.write(f"[General]\nTcpServerPort = {TCP_PORT}\n\n"
                f"[UdpEndpoint in]\nMode = Server\nAddress = 127.0.0.1\nPort = {UDP_PORT}\n\n{main_conf}")
    if dropin_conf:
        with open(os.path.join(conf_dir, "dropin.conf"), "w") as f:
            f.write(dropin_conf)
    return subprocess.Popen([binary, "-c", conf, "-d", conf_dir],
                            stdout=sys.stdout.fileno(), stderr=sys.stdout.fileno())


def router_accepted_all(clients):
    """True if the other clients receive the last one's message, i.e. the router accepted all."""
    clients[-1].send_command()
    return all("COMMAND_LONG" in c.received() for c in clients[:-1])


def wait_for_tcp_server(proc):
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline and proc.poll() is None:
        try:
            socket.create_connection(("127.0.0.1", TCP_PORT)).close()
            return True
        except OSError:
            time.sleep(0.1)
    return False


def run_case(binary, main_conf, dropin_conf=None, expect_coalescing=False):
    with tempfile.TemporaryDirectory() as tmp:
        proc = start_router(binary, tmp, main_conf, dropin_conf)
        try:
            if not wait_for_tcp_server(proc):
                return False, "router did not start"
            clients = [Client(200)]
            time.sleep(0.2)
            clients.append(Client(201))
            if not router_accepted_all(clients):
                return False, "router did not accept both clients"
            sender = Sender()

            sender.send_heartbeat()
            heartbeat_delivered = ["HEARTBEAT" in c.received() for c in clients]

            if expect_coalescing:
                sender.send_command()
                flushed_by_command = [{"HEARTBEAT", "COMMAND_LONG"} <= c.received() for c in clients]
                ok = not any(heartbeat_delivered) and all(flushed_by_command)
                detail = f"heartbeat delivered: {heartbeat_delivered}, flushed by command: {flushed_by_command}"
            else:
                ok = all(heartbeat_delivered)
                detail = f"heartbeat delivered: {heartbeat_delivered}"

            return ok, detail
        finally:
            proc.terminate()
            proc.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="TCP server coalescing test")
    parser.add_argument("-b", "--binary", default="./build/src/mavlink-routerd", help="path to mavlink-routerd")
    args = parser.parse_args()

    results = {
        "no_coalescing_by_default": run_case(args.binary, ""),
        "coalescing_flushed_by_nodelay_msg": run_case(args.binary, CONFIGURED, expect_coalescing=True),
        "dropin_overrides_coalescing": run_case(args.binary, CONFIGURED, "[TcpServer]\nCoalesceMs = 0\n"),
    }
    for name, (ok, detail) in results.items():
        print(f"{'OK  ' if ok else 'FAIL'} {name}: {detail}")
    sys.exit(0 if all(ok for ok, _ in results.values()) else 1)
