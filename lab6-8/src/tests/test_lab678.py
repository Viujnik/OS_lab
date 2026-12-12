import os
import random
import re
import select
import signal
import subprocess
import sys

program = sys.argv[1]
process = subprocess.Popen([program], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, bufsize=0)
buffer = bytearray()

def send(text):
    process.stdin.write(text.encode())

def read():
    while b"\n" not in buffer:
        assert select.select([process.stdout], [], [], 5)[0], "response timed out"
        chunk = os.read(process.stdout.fileno(), 8192)
        assert chunk, "controller stopped unexpectedly"
        buffer.extend(chunk)
    line, _, left = buffer.partition(b"\n")
    buffer[:] = left
    return line.decode()

def expect(command, expected):
    send(command + "\n")
    actual = read()
    assert actual == expected, (command, expected, actual)

def create(command):
    send(command + "\n")
    out = read()
    assert re.fullmatch(r"Ok: [0-9]+", out), (command, out)
    return int(out.split()[1])

try:
    expect("ping 99", "Error: Not found")
    expect("create 20 99", "Error: Parent not found")
    p10 = create("create 10 -1")
    p20 = create("create 20 10")
    p30 = create("create 30 20")
    p15 = create("create 15 10")
    expect("create 20 -1", "Error: Already exists")
    expect("exec 30\nabracadabra\nabra", "Ok:30:0;7")
    expect("exec 30\naaaaa\naa", "Ok:30:0;1;2;3")
    expect("exec 30\nabc\nz", "Ok:30:-1")
    expect("exec 30\n\nz", "Ok:30:-1")
    expect("exec 30\ntext\n", "Error:30: Invalid text or pattern")
    expect("exec 99\nabc\na", "Error:99: Not found")
    expect("remove 15", "Ok")
    expect("ping 15", "Error: Not found")
    expect("ping 30", "Ok: 1")
    p15 = create("create 15")
    p16 = create("create 16 15")
    expect("remove 15", "Ok")
    expect("ping 16", "Ok: 1")
    expect("ping 30", "Ok: 1")

    random.seed(11)
    for _ in range(50):
        text = "".join(random.choices("abc", k=random.randint(0, 40)))
        pattern = "".join(random.choices("abc", k=random.randint(1, 6)))
        hits = ";".join(str(i) for i in range(len(text)) if text.startswith(pattern, i))
        expect(f"exec 30\n{text}\n{pattern}", f"Ok:30:{hits or '-1'}")

    os.kill(p30, signal.SIGSTOP)
    try:
        send("exec 30\nabracadabra\nabra\nexec 10\naaaa\naa\n")
        assert read() == "Ok:10:0;1;2"
    finally:
        os.kill(p30, signal.SIGCONT)
    assert read() == "Ok:30:0;7"

    os.kill(p20, signal.SIGKILL)
    expect("ping 10", "Ok: 1")
    expect("ping 20", "Ok: 0")
    expect("ping 30", "Ok: 0")
    expect("exec 30\nabc\na", "Error:30: Node is unavailable")
    expect("remove 20", "Error: Node is unavailable")
    expect("create 40 30", "Error: Parent is unavailable")
    expect("ping 16", "Ok: 1")
    p40 = create("create 40 10")
    expect("exec 40\nabc\na", "Ok:40:0")

    # Убийство головы обрывает только её ветку
    os.kill(p10, signal.SIGKILL)
    expect("ping 40", "Ok: 0")
    expect("ping 16", "Ok: 1")
    p50 = create("create 50 -1")
    expect("remove 50", "Ok")
    p50 = create("create 50 -1")
    send("exec 16\nabc\na\nexec 50\nabc\nb\nexit\n")
    assert {read(), read()} == {"Ok:16:0", "Ok:50:1"}
    assert process.wait(5) == 0, process.stderr.read()
    for pid in (p10, p20, p30, p40, p16, p50):
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            continue
        raise AssertionError(f"child {pid} is still running")
finally:
    if process.poll() is None:
        process.terminate()
        process.wait(5)

print("Passed: chain insertion and removal, search and edge cases, asynchronous replies, SIGKILL, cleanup")
