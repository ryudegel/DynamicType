import pathlib
import subprocess
import sys
import tempfile
import time
import statistics

exe, apps, topics = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
op = sys.argv[4] if len(sys.argv) > 4 else 'mixed'
domain = 28763
segment = topics * 10000 * 1024 + 16 * 1024 * 1024
with tempfile.TemporaryDirectory() as tmp:
    gate = pathlib.Path(tmp) / "gate"
    children = []
    def args(mode, idx=0):
        return [exe, str(domain), str(segment), str(topics), mode, str(idx), str(gate), op]
    def wait_ready(paths, processes):
        deadline = time.monotonic() + 180
        while not all(p.exists() for p in paths):
            if any(p.poll() is not None for p in processes) or time.monotonic() > deadline:
                raise RuntimeError("worker startup failed")
            time.sleep(.02)
    subprocess.run(args("cleanup"), check=True, timeout=20)
    try:
        parent = subprocess.Popen(args("init"))
        children.append(parent)
        wait_ready([pathlib.Path(str(gate)+".init")], [parent])
        workers = [subprocess.Popen(args("worker", i), stdout=subprocess.PIPE, text=True)
                   for i in range(apps)]
        children.extend(workers)
        wait_ready([pathlib.Path(str(gate)+"."+str(i)) for i in range(apps)], workers)
        start = time.monotonic()
        gate.touch()
        rows = []
        for p in workers:
            out, _ = p.communicate(timeout=120)
            if p.returncode:
                raise RuntimeError("worker failed: "+str(p.returncode))
            rows.append([float(v) for v in out.strip().split(",")])
        elapsed = time.monotonic()-start
        pathlib.Path(str(gate)+".stop").touch()
        if parent.wait(timeout=30):
            raise RuntimeError("final record count mismatch")
        print(f"operation={op}")
        if op != 'mixed':
            print(f"mean_worker_p50_us={statistics.mean(r[6] for r in rows):.3f},mean_lock_wait_us={statistics.mean(r[7] for r in rows):.3f},mean_lock_hold_us={statistics.mean(r[8] for r in rows):.3f}")
        print(f"apps={apps},topics={topics},records_per_topic=10000,iterations_per_sec={apps*2000/elapsed:.2f}")
        print(f"mean_us={statistics.mean(r[2] for r in rows):.3f},worst_worker_p99_us={max(r[3] for r in rows):.3f},worst_worker_p999_us={max(r[4] for r in rows):.3f},max_us={max(r[5] for r in rows):.3f}")
        print(f"worker_elapsed_min={min(r[1] for r in rows):.6f},worker_elapsed_max={max(r[1] for r in rows):.6f}")
    finally:
        for p in children:
            if p.poll() is None:
                p.kill()
            p.wait()
        subprocess.run(args("cleanup"), check=True, timeout=20)
