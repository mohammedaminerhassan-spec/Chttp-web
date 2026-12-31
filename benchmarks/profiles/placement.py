"""Compare a single HTTP listening port using the actual Linux cpuset."""
import http.client
import os
from pathlib import Path
import re
import statistics
import subprocess
import time
from compare import base, latency, memory, out

cpus = sorted(os.sched_getaffinity(0))
if len(cpus) < 4:
    raise SystemExit("Four logical CPUs required for these layouts")
groups = {}
for cpu in cpus:
    topology = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
    core = tuple((topology/item).read_text().strip() for item in ("physical_package_id","core_id"))
    groups.setdefault(core,[]).append(cpu)
# Use one logical CPU of each core first, followed by SMT siblings.
order = [g[i] for i in range(len(cpus)) for g in groups.values() if i < len(g)]
a,b,c,d = order[:4]
print("Logical CPUs grouped by core",groups)
layouts = [
    ("default",2,2,None,None,32),
    ("blocking",2,2,None,None,0),
    ("one-worker",1,3,[a],[b,c,d],32),
    ("split",2,2,[a,b],[c,d],32),
    ("packed",2,2,[a,c],[b,d],32),
    ("pinned",2,2,[a,b],None,32),
    ("four",4,2,[a,b,c,d],None,32),
    ("shared",4,4,None,None,32),
]
samples = {}
def mask(cores):
    return ["taskset","-c",",".join(map(str,cores))] if cores else []

def measure(layout, turn, levels):
    name,workers,clients,host,load,spin = layout
    env = dict(os.environ, THREADS=str(workers), PIN_THREADS=str(int(bool(host))),
               SPIN_ITERS=str(spin), PORT="18300", HTTP_HEADERS="1")
    server = subprocess.Popen(mask(host)+["performance/bench_chttp"],env=env)
    try:
        for _ in range(100):
            assert server.poll() is None
            conn = http.client.HTTPConnection("127.0.0.1",18300,timeout=4)
            try:
                conn.request("GET","/plaintext")
                r = conn.getresponse()
                assert r.status == 200 and r.getheader("Date") and r.getheader("Server") and r.read()==b"Hello, World!"
                conn.close()
                break
            except ConnectionRefusedError:
                time.sleep(.03)
        else:
            raise RuntimeError(name+" not ready")
        cmd = mask(load)+["wrk",f"-t{clients}","--latency"]
        url = base+"/plaintext"
        subprocess.run(cmd+["-d1s","-c24",url],stdout=subprocess.DEVNULL,timeout=8,check=True)
        for n in levels:
            assert n % clients == 0
            before = Path(f"/proc/{server.pid}/stat").read_text().split()
            raw = subprocess.check_output(cmd+["-d3s",f"-c{n}",url],text=True,timeout=12,stderr=subprocess.STDOUT)
            after = Path(f"/proc/{server.pid}/stat").read_text().split()
            (out/f"{name}-{n}-{turn}.txt").write_text(raw)
            if "Socket errors:" in raw or "Non-2xx" in raw:
                raise RuntimeError(raw)
            count = int(re.search(r"(\d+) requests in",raw)[1])
            rps = float(re.search(r"Requests/sec:\s+([\d.]+)",raw)[1])
            ticks = sum(int(after[k])-int(before[k]) for k in (13,14))
            row = (rps,latency(raw,"Latency"),latency(raw,"99%"),memory(server.pid)[1],
                   1e9*ticks/os.sysconf("SC_CLK_TCK")/count)
            print("SAMPLE",name,n,turn,*row)
            samples.setdefault((name,n),[]).append(row)
    finally:
        server.terminate()
        try:
            server.wait(timeout=4)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()

for layout in layouts:
    measure(layout,0,[12,24,48,96])
for layout in layouts[::-1]:
    measure(layout,1,[96,48,24,12])
with open(os.environ["GITHUB_STEP_SUMMARY"],"a") as summary:
    print("Static musl performance profile. HTTP/1.1 plaintext, one port, no pipelining. "
          "Two 3s trials per layout, reverse order. CPU groups",groups,file=summary)
    print("\n| Layout | Connections | RPS | Mean us | p99 us | Peak KiB | CPU ns/req |\n|---|---:|---:|---:|---:|---:|---:|",file=summary)
    for (name,n),rows in sorted(samples.items()):
        cells = [str(round(max(v) if i==3 else statistics.mean(v),2)) if all(v) else "n/a"
                 for i,v in enumerate(zip(*rows))]
        line = f"| {name} | {n} | "+" | ".join(cells)+" |"
        print(line)
        print(line,file=summary)
