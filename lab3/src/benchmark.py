import argparse
from pathlib import Path
import re
import statistics
import subprocess


SIZES = (256, 512, 1024, 2048)
THREADS = (1, 2, 4, 8)
STEPS = 20
REPETITIONS = 7


def filtration_ms(program, workers, data):
    result = subprocess.run(
        [program, "-t", str(workers), "-q"],
        input=data,
        capture_output=True,
        text=True,
        check=True,
    )
    timing = re.fullmatch(
        r"\[Threads: (\d+)\] Чистое время фильтрации: (\d+\.\d+) мс",
        result.stderr.strip(),
    )
    if timing is None or int(timing[1]) != workers:
        raise ValueError(f"Неожиданный вывод программы: {result.stderr!r}")
    return float(timing[2])


def main():
    parser = argparse.ArgumentParser(description="Сравнить время фильтрации матриц N × N")
    parser.add_argument("program", type=Path, help="Путь к собранной программе ЛР3")
    program = str(parser.parse_args().program.resolve(strict=True))

    print("N\tthreads\tmedian_ms\tmin_ms\tmax_ms\tT1/Tp")
    for size in SIZES:
        row = " ".join(str(column % 10) for column in range(size)) + "\n"
        data = f"{size} {size}\n3 3\n{STEPS}\n" + row * size + "0 1 0\n1 1 1\n0 1 0\n"
        for workers in THREADS:
            filtration_ms(program, workers, data)
        samples = {workers: [] for workers in THREADS}
        for _ in range(REPETITIONS):
            for workers in THREADS:
                samples[workers].append(filtration_ms(program, workers, data))

        baseline = statistics.median(samples[1])
        for workers, times in samples.items():
            median = statistics.median(times)
            print(
                f"{size}\t{workers}\t{median:.2f}\t{min(times):.2f}\t"
                f"{max(times):.2f}\t{baseline / median:.2f}",
                flush=True,
            )


if __name__ == "__main__":
    main()
