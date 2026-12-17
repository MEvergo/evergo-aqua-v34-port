#!/usr/bin/env python3
"""Run the real syscall consumer; guest poweroff alone is not a passing test."""
import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("--kernel", type=Path, required=True)
parser.add_argument("--initrd", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
parser.add_argument("--qemu-root", type=Path, required=True)
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
serial = (args.output / "serial.log").resolve()
qemu_root = args.qemu_root.resolve()
env = dict(os.environ)
env["LD_LIBRARY_PATH"] = str(qemu_root / "usr/lib")

with tempfile.TemporaryDirectory(prefix="shadowhook-qmp-") as tmp:
    path = str(Path(tmp) / "socket")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
        listener.bind(path)
        listener.listen(1)
        listener.settimeout(5)
        command = [str(qemu_root / "usr/bin/qemu-system-aarch64"),
                   "-machine", "virt,gic-version=2", "-cpu", "cortex-a57",
                   "-smp", "2", "-m", "512M", "-display", "none",
                   "-nodefaults", "-serial", "file:" + str(serial),
                   "-monitor", "none", "-qmp", "unix:" + path + ",server=off",
                   "-S", "-no-reboot", "-kernel", str(args.kernel.resolve()),
                   "-initrd", str(args.initrd.resolve()),
                   "-append", "console=ttyAMA0 earlycon rdinit=/init panic=1 oops=panic"]
        with (args.output / "qemu.log").open("w") as hostlog:
            process = subprocess.Popen(command, env=env, stdout=hostlog,
                                       stderr=subprocess.STDOUT)
            try:
                connection, _ = listener.accept()
                with connection, connection.makefile("rwb", buffering=0) as qmp:
                    connection.settimeout(60)
                    events = []
                    greeting = json.loads(qmp.readline())
                    if "QMP" not in greeting:
                        raise RuntimeError("missing QMP greeting")
                    qmp.write(b'{"execute":"qmp_capabilities"}\n')
                    while True:
                        message = json.loads(qmp.readline())
                        if "return" in message:
                            break
                        if "error" in message:
                            raise RuntimeError(str(message))
                    qmp.write(b'{"execute":"cont"}\n')
                    shutdown = None
                    for line in qmp:
                        message = json.loads(line)
                        events.append(message)
                        if message.get("event") == "SHUTDOWN":
                            shutdown = message.get("data", {})
                            break
                    (args.output / "qmp.json").write_text(json.dumps(events, indent=2))
                status = process.wait(timeout=5)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=5)
        text = serial.read_text(errors="replace") if serial.exists() else ""
        print(text, end="")
        if status != 0 or not shutdown or shutdown.get("guest") is not True or shutdown.get("reason") != "guest-shutdown":
            raise SystemExit(f"FAIL: QEMU status={status}, shutdown={shutdown}")
        if "SHADOWHOOK_GUEST_PASS" not in text or "SHADOWHOOK_GUEST_FAIL" in text:
            raise SystemExit("FAIL: missing successful real consumer completion")
        print("PASS: real syscall consumer, microbenchmark and QMP guest-shutdown")
