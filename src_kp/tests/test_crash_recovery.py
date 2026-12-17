"""Integration tests against a built Docker image (default: os-lab-kp)."""

import os
import subprocess
import sys
import tempfile
import time
import uuid

image = sys.argv[1] if len(sys.argv) > 1 else "os-lab-kp"
container = "os-kp-crash-" + uuid.uuid4().hex[:8]
volume = container + "-data"


def docker(*args, expected=0, **kwargs):
    result = subprocess.run(
        ["docker", *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        timeout=30, **kwargs,
    )
    if expected is not None:
        assert result.returncode == expected, (args, result.returncode, result.stdout)
    return result.stdout.decode()


def wait_for(read, marker, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        text = read()
        if marker in text:
            return text
        time.sleep(0.05)
    raise AssertionError((marker, text))


class Client:
    def __init__(self, login):
        self.log = tempfile.TemporaryFile()
        self.process = subprocess.Popen(
            ["docker", "exec", "-i", container, "sh", "-c",
             'echo $$; exec client "$1"', "sh", login],
            stdin=subprocess.PIPE, stdout=self.log, stderr=subprocess.STDOUT,
        )
        self.pid = wait_for(self.output, "Connected").splitlines()[0]

    def output(self):
        return os.pread(self.log.fileno(), 100000, 0).decode()

    def command(self, command, marker):
        offset = len(self.output())
        self.process.stdin.write((command + "\n").encode())
        self.process.stdin.flush()
        return wait_for(lambda: self.output()[offset:], marker)

    def close(self, kill=False):
        if self.process.poll() is None:
            if kill:
                docker("exec", container, "kill", "-KILL", self.pid)
                assert self.process.wait(timeout=5) == 137, self.output()
            else:
                self.command("/exit", "Disconnected")
                assert self.process.wait(timeout=5) == 0, self.output()
        self.process.stdin.close()
        self.log.close()


def one_shot(login, commands, expected=0):
    return docker("exec", "-i", container, "client", login,
                  input=commands.encode(), expected=expected)


def server_ready(previous=0):
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        if docker("logs", container).count("Server started") > previous:
            return
        time.sleep(0.05)
    raise AssertionError(docker("logs", container))


clients = []
try:
    docker("run", "--init", "-d", "--name", container,
           "-v", f"{volume}:/app/data", image)
    server_ready()

    docker("exec", container, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
           "-I/app/include", "/app/tests/crash_probe.c", "/opt/chat-build/libchat_ipc.a",
           "-pthread", "-lrt", "-o", "/tmp/crash_probe")
    print(docker("exec", container, "/tmp/crash_probe").strip())

    bob = Client("bob")
    clients.append(bob)
    alice = Client("alice")
    clients.append(alice)
    alice.command("/send bob persisted-before-kill", "Saved and queued for recipient")
    wait_for(bob.output, "persisted-before-kill")
    assert "Login is already connected" in one_shot("alice", "", expected=1)
    alice.close(kill=True)
    clients.remove(alice)

    # После SIGKILL тот же логин видит сохранённый диалог
    out = one_shot("alice", "/history bob\n/exit\n")
    assert "persisted-before-kill" in out, out
    print("PASS SIGKILL, same login, preserved history, live duplicate rejected")

    # Повторные аварии при смене логинов не расходуют все 16 слотов
    for index in range(20):
        client = Client(f"dead{index}")
        client.close(kill=True)

    users = bob.command("/users", "-- End --")
    assert users.strip().splitlines() == ["bob", "-- End --"], users
    print("PASS 20 consecutive client deaths and registry cleanup")

    # Реестр и очередь оставлены захваченными погибшим процессом
    with tempfile.TemporaryFile() as log:
        probe = subprocess.Popen(
            ["docker", "exec", "-i", container, "/tmp/crash_probe", "hold"],
            stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
        )
        output = wait_for(lambda: os.pread(log.fileno(), 10000, 0).decode(), "READY")
        docker("exec", container, "kill", "-KILL", output.split()[0])
        assert probe.wait(timeout=5) == 137

    out = one_shot("fault", "/users\n/exit\n")
    assert "Connected" in out and "Disconnected" in out, out
    print("PASS dead owner of registry and inbox mutexes, slot reclaimed")

    # Полная вместимость, ещё один живой клиент получает отказ
    for index in range(15):
        clients.append(Client(f"live{index}"))
    out = one_shot("overflow", "", expected=1)
    assert "No space left on device" in out, out
    clients[-1].close(kill=True)
    clients.pop()
    assert "Connected" in one_shot("overflow", "/exit\n")
    print("PASS 16 live slots, refusal at capacity, slot recovered after kill")

    for client in clients[1:]:
        client.close()
    clients = [bob]

    # Аварийная остановка всего контейнера и повторный запуск с тем же томом
    started = docker("logs", container).count("Server started")
    docker("kill", "--signal=KILL", container)
    bob.process.wait(timeout=5)
    bob.process.stdin.close()
    bob.log.close()
    clients = []
    docker("start", container)
    server_ready(started)
    restored = one_shot("alice", "/users\n/history bob\n/exit\n")
    assert "persisted-before-kill" in restored and "\nbob\n" not in restored, restored
    print("PASS container SIGKILL, restart, preserved history and fresh registry")
    docker("stop", "-t", "15", container)
finally:
    docker("rm", "-f", container, expected=None)
    docker("volume", "rm", volume, expected=None)
    for client in clients:
        if client.process.poll() is None:
            client.process.terminate()
