"""Four validators pass several epochs of ten seconds.

State that outlived an epoch stopped the network from the third one, and the test nodes were restarted too often to
show it."""
import os
from pathlib import Path
import random
import re
import shutil
import socket
import subprocess
import sys
import tempfile

EPOCHS = 6
HOLD_SECONDS = 75


def free_ports(count):
    # Below the range of outgoing connections: the script refuses a port that any of them has
    while True:
        base = random.randrange(20000, 30000)
        listeners = []
        try:
            for port in range(base, base + count):
                listeners.append(socket.create_server(("127.0.0.1", port)))
            return base
        except OSError:
            continue
        finally:
            for listener in listeners:
                listener.close()


def main():
    # The audits at the end read sections packed with zstd
    if subprocess.run(["python3", "-c", "import compression.zstd"], stderr=subprocess.DEVNULL).returncode != 0:
        print("Skipped: python3 in PATH is older than 3.14")
        sys.exit(77)
    build = Path(sys.argv[1]).resolve()
    scripts = Path(__file__).resolve().parent.parent / "scripts"
    work = Path(tempfile.mkdtemp(prefix="extrachain-shadow-epochs-"))
    seed = work / "seed"
    log = work / "soak.log"
    success = False
    try:
        with (work / "generate.log").open("w") as output:
            subprocess.run([build / "extrachain-gen-sections", "2019", seed], stdout=output, stderr=output,
                           check=True, timeout=120)
        environment = os.environ | {
            "EXTRACHAIN_TEST_BUILD": str(build),
            "EXC_SHADOW_WORK": str(work / "run"),
            "EXC_SHADOW_COMMITTEE_SIZE": "4",
            "EXC_SHADOW_SENDERS": "2",
            "EXC_SHADOW_PER_SENDER": "4",
            "EXC_SHADOW_EPOCH_MS": "10000",
            "EXC_SHADOW_BOOTSTRAP_EPOCHS": "24",
            "EXC_SHADOW_RUN_SECONDS": "300",
            "EXC_SHADOW_HOLD_S": str(HOLD_SECONDS),
            "EXC_SHADOW_MAX_FINALITY_GAP_S": "25",
            "EXC_SHADOW_EPOCH_END_LEAD_MS": "3000 2000",
        }
        with log.open("w") as output:
            result = subprocess.run(["bash", scripts / "shadow_soak.sh", seed, str(free_ports(64))],
                                    env=environment, stdout=output, stderr=output, timeout=540)
        if result.returncode != 0:
            raise RuntimeError(f"The run failed with code {result.returncode}")
        for index in range(4):
            text = (work / "run" / f"node-{index}.log").read_text(errors="replace")
            epochs = [int(value) for value in re.findall(r"\[Shadow\] Started epoch (\d+)", text)]
            if not epochs or max(epochs) < EPOCHS:
                raise RuntimeError(f"Node {index} came to epoch {max(epochs, default=1)} of {EPOCHS}")
        print(f"Four validators passed {EPOCHS} epochs or more")
        success = True
    finally:
        if success:
            shutil.rmtree(work)
        else:
            print(f"Failure evidence: {work}", file=sys.stderr)
            if log.exists():
                print(log.read_text(errors="replace")[-4000:], file=sys.stderr)


if __name__ == "__main__":
    main()
