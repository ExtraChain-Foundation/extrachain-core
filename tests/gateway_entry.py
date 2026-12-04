"""A node enters the network through one gateway and later through its address book only.

S serves a generated chain. B joins through S and stays. C knows only B: it must learn S from B,
connect to S itself, and synchronize. Then B stops, and C starts again without a dial of its own:
only the address book on its disk can bring it back into the network.
"""

import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def free_port(host):
    with socket.socket() as listener:
        listener.bind((host, 0))
        return listener.getsockname()[1]


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)


def start(node, arguments, home, host, log, minimum_peers=None):
    environment = dict(os.environ, EXC_BIND_IP=host)
    if minimum_peers is not None:
        environment["EXC_JOIN_MIN_PEERS"] = str(minimum_peers)
    home.mkdir(parents=True, exist_ok=True)
    with log.open("a") as output:
        return subprocess.Popen([node, *arguments], cwd=home, env=environment, stdout=output, stderr=output)


def wait_for(path, text, process, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and process.poll() is None:
        if path.exists() and text in path.read_text(errors="replace"):
            return
        time.sleep(0.2)
    raise RuntimeError(f"{path.name} does not contain '{text}'")


def main():
    generator, node = [str(Path(value).resolve()) for value in sys.argv[1:3]]
    work = Path(tempfile.mkdtemp(prefix="extrachain-gateway-entry-"))
    processes = []
    success = False
    try:
        seed = work / "server" / "data"
        with (work / "generate.log").open("w") as output:
            subprocess.run([generator, "2000", str(seed)], stdout=output, stderr=output, check=True, timeout=60)
        target = int(json.loads((seed / "dag" / "range").read_text())["last"])

        hosts = {"server": "127.0.0.1", "relay": "127.0.0.2", "client": "127.0.0.3"}
        ports = {name: free_port(host) for name, host in hosts.items()}

        server_log = work / "server.log"
        server = start(node, ["serve", "data", str(ports["server"])], seed.parent, hosts["server"], server_log)
        processes.append(server)
        wait_for(server_log, "[node-run] serving from", server, 60)

        # The relay never reaches this target, so it stays in the network until the test stops it
        relay_log = work / "relay.log"
        relay = start(node,
                      ["join", "data", hosts["server"], str(10**12), str(ports["relay"]), str(ports["server"])],
                      work / "relay", hosts["relay"], relay_log)
        processes.append(relay)
        wait_for(relay_log, "conns=1", relay, 60)

        client_log = work / "client.log"
        client = start(node,
                       ["join", "data", hosts["relay"], str(target), str(ports["client"]), str(ports["relay"])],
                       work / "client", hosts["client"], client_log, minimum_peers=2)
        processes.append(client)
        if client.wait(timeout=240) != 0:
            raise RuntimeError("The client did not reach the server through the relay")
        server_endpoint = f"[node-run] outgoing peer {hosts['server']}:{ports['server']}"
        if server_endpoint not in client_log.read_text(errors="replace"):
            raise RuntimeError("The client did not dial the server address that the relay sent")

        stop(relay)
        restart_log = work / "client-restart.log"
        restart = start(node, ["join", "data", "-", str(target), str(ports["client"])],
                        work / "client", hosts["client"], restart_log, minimum_peers=1)
        processes.append(restart)
        if restart.wait(timeout=240) != 0:
            raise RuntimeError("The client did not enter the network through its address book")
        if server_endpoint not in restart_log.read_text(errors="replace"):
            raise RuntimeError("The restarted client did not dial the server from its address book")

        print(f"The client entered through one gateway, found the server, and came back through its address book "
              f"({target + 1} sections)")
        success = True
    finally:
        for process in reversed(processes):
            stop(process)
        if success:
            shutil.rmtree(work)
        else:
            print(f"Failure evidence: {work}", file=sys.stderr)
            for name in ("generate.log", "server.log", "relay.log", "client.log", "client-restart.log"):
                path = work / name
                if path.exists():
                    print(f"--- {name}", file=sys.stderr)
                    print(path.read_text(errors="replace")[-3000:], file=sys.stderr)


if __name__ == "__main__":
    main()
