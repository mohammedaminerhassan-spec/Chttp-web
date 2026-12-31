"""Run all servers sequentially on one machine. Never treat failures as slow results."""
import http.client
import json
import os
from pathlib import Path
import random
import re
import socket
import statistics as st
import subprocess as sp
import time

OUT = Path("results")
OUT.mkdir(exist_ok=True)
GO = ["fasthttp", "Fiber", "Gin", "net-http"]
NAMES = ["Chttp", "H2O", "May", "Drogon", "uWebSockets", "Cinatra",
         "Actix", "Hyper", "Axum", "Kestrel", "Vertx", "Ntex", *GO]
CASES = [("plaintext", 1), ("json", 1), ("plaintext", 16), ("json", 16)]
# Give every server the same CPU set, one logical CPU per physical core.
cores = {}
for cpu in sorted(os.sched_getaffinity(0)):
    topo = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
    key = tuple((topo/k).read_text().strip() for k in ("physical_package_id", "core_id"))
    cores.setdefault(key,cpu)
if len(cores) < 2:
    raise SystemExit("Need two physical cores")
mask = ",".join(map(str,list(cores.values())[:2]))
unavailable = {}
summary = open(os.environ["GITHUB_STEP_SUMMARY"], "a")
def report(line=""):
    print(line)
    print(line, file=summary, flush=True)

def read_one(f, path):
    status = f.readline()
    if not status.startswith(b"HTTP/1.1 200 "):
        raise ValueError(repr(status[:100]))
    headers = http.client.parse_headers(f)
    kind = "application/json" if path == "json" else "text/plain"
    if headers.get_content_type() != kind or not headers.get("Content-Type"):
        raise ValueError(str(headers))
    if headers.get("Transfer-Encoding","").lower() == "chunked":
        chunks = []
        while True:
            size = int(f.readline().split(b";")[0], 16)
            if not size:
                http.client.parse_headers(f)
                break
            chunks.append(f.read(size))
            if f.read(2) != b"\r\n":
                raise ValueError("invalid chunk terminator")
        body = b"".join(chunks)
    else:
        body = f.read(int(headers["Content-Length"]))
    if body != (b'{"message":"Hello, World!"}' if path == "json" else b"Hello, World!"):
        raise ValueError(repr(body[:100]))
    return headers

def request(path):
    return f"GET /{path} HTTP/1.1\r\nHost: localhost\r\n\r\n".encode()

def probe(port):
    # Pipelined mixed responses must arrive in order on one connection.
    with socket.create_connection(("127.0.0.1", port), timeout=3) as sock:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        with sock.makefile("rb") as f:
            paths = ["json","plaintext"] * 8
            sock.sendall(b"".join(map(request, paths)))
            for path in paths:
                headers = read_one(f, path)
            return list(headers.keys())

def load(port, path, depth, seconds, conns=96):
    cmd = ["wrk", "-t2", f"-c{conns}", f"-d{seconds}s", "--latency"]
    if path == "mixed":
        cmd += ["-s", "mixed.lua"]
    elif depth > 1:
        cmd += ["-s","../pipeline.lua"]
    cmd += [f"http://127.0.0.1:{port}/{path}"]
    if depth > 1 and path != "mixed":
        cmd += ["--", "/"+path, str(depth)]
    out = sp.check_output(cmd, text=True, stderr=sp.STDOUT, timeout=seconds+12)
    if "Socket errors:" in out or "Non-2xx" in out:
        raise ValueError(out[-400:])
    return out

def micros(value):
    match = re.fullmatch(r"([\d.]+)(us|ms|s|ns)",value)
    if not match:
        print("Unavailable wrk latency sample", repr(value))
        return None
    v = float(match[1])*dict(us=1,ms=1000,s=1000000,ns=.001)[match[2]]
    return v or None

def trial(name, stage, idx, seconds):
    port = 18200 + idx
    exe = Path("bin") / ("Go" if name in GO else name)
    cmd = [str(exe)]
    if name == "Vertx":
        cmd = ["java","-XX:ActiveProcessorCount=2","-cp","bin/Vertx:bin/Vertx/*","Server"]
    elif name == "Kestrel":
        cmd = ["dotnet", str(exe / "Kestrel.dll")]
    else:
        exe.chmod(0o755)
    if name in GO:
        cmd += [name]
    cmd = ["taskset","-c",mask] + cmd
    env = dict(os.environ, PORT=str(port), THREADS="2", GOMAXPROCS="2", PIN_THREADS="1",
               HTTP_HEADERS="1", DOTNET_PROCESSOR_COUNT="2", USE_IO_URING="0")
    tag = OUT / f"{stage}-{name}"
    with tag.with_suffix(".log").open("w") as log:
        proc = sp.Popen(cmd,env=env,stdout=log,stderr=log)
        try:
            for attempt in range(180):
                if proc.poll() is not None:
                    raise RuntimeError(tag.with_suffix(".log").read_text()[-350:])
                try:
                    headers = probe(port)
                    break
                except ConnectionRefusedError:
                    time.sleep(.08)
            else:
                raise RuntimeError("startup timeout")
            load(port,"plaintext",16,1)
            load(port,"json",1,2)
            row = []
            cases = [(path,depth,96) for path,depth in CASES]
            cases.extend([("plaintext",1,24),("plaintext",1,48)])
            if stage.startswith("Final") or stage == "Profile":
                cases.extend([("mixed",16,96),("json",1,8)])
            for path, depth, conns in cases:
                log.write(f"\n{path} depth={depth} connections={conns}\n")
                def ticks():
                    stat = Path(f"/proc/{proc.pid}/stat").read_text().split()
                    return int(stat[13])+int(stat[14])
                before = ticks()
                raw = load(port,path,depth,seconds,conns)
                elapsed = (ticks()-before)/os.sysconf("SC_CLK_TCK")
                count = int(re.search(r"(\d+) requests in",raw)[1])
                log.write(raw)
                rate = float(re.search(r"Requests/sec:\s+([\d.]+)",raw)[1])
                if rate <= 0 or proc.poll() is not None:
                    raise RuntimeError("no completions or exited")
                def latency(pattern):
                    m = re.search(pattern,raw)
                    return micros(m[1]) if m else None
                row.append([rate,latency(r"Latency\s+(\S+)"),
                            latency(r"99%\s+(\S+)"),round(1e9*elapsed/count)])
            rss = int(re.search(r"VmHWM:\s+(\d+)",Path(f"/proc/{proc.pid}/status").read_text())[1])
            data = dict(row=row,rss=rss,headers=headers)
            tag.with_suffix(".json").write_text(json.dumps(data))
            print("TRIAL",stage,name,json.dumps(data))
            return data
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except sp.TimeoutExpired:
                proc.kill()
                proc.wait()

def rank(pool, label):
    rows = {}
    for name, samples in pool.items():
        def med(i,j):
            values = [s["row"][i][j] for s in samples]
            return round(st.median(values)) if all(values) else None
        rates = [med(i,0) for i in range(4)]
        if label == "Final":
            print("PROFILE", name, "mixed16 RPS/mean", med(6,0), med(6,1),
                  "8conns JSON RPS/mean/p99", med(7,0), med(7,1), med(7,2),
                  "CPU ns/req", [med(i,3) for i in range(8)])
        rows[name] = dict(rates=rates,low=[[med(i,j) for j in range(3)] for i in (4,5)],score=st.geometric_mean(rates),
                          mean=[med(i,1) for i in range(4)],p99=[med(i,2) for i in range(4)],
                          peak=max(s["rss"] for s in samples))
    order = sorted(rows,key=lambda k:rows[k]["score"],reverse=True)
    report(f"## {label}")
    report("| Server | Plain | JSON | Plain x16 | JSON x16 | Geomean | Mean us in same order | Single p99 us P/J | Peak KiB |")
    report("|---|---:|---:|---:|---:|---:|---|---|---:|")
    for n in order:
        r = rows[n]
        report(f"| {n} | "+ " | ".join(map(str,r["rates"])) + f" | {r['score']:.0f} | {r['mean']} | {r['p99'][:2]} | {r['peak']} |")
    report()
    report("### Plain HTTP, no pipeline")
    report("| Server | RPS 24 | Mean us | p99 us | RPS 48 | Mean us | p99 us |")
    report("|---|---:|---:|---:|---:|---:|---:|")
    for n in sorted(order,key=lambda n:rows[n]["low"][1][0],reverse=True):
        report(f"| {n} | "+" | ".join(str(v) for triple in rows[n]["low"] for v in triple)+" |")
    report()
    (OUT/f"{label}.json").write_text(json.dumps(rows,indent=2))
    return order

def run(names, rounds, duration, label):
    pool = {n:[] for n in names}
    for i in range(rounds):
        for n in (names if i%2==0 else names[::-1]):
            if n not in pool:
                continue
            try:
                sample = trial(n,label+str(i),entries.index(n)+20*i,duration)
                pool[n].append(sample)
            except Exception as e:
                unavailable[n] = str(e)[:450]
                print("UNRANKED",n,repr(e)[:450])
                del pool[n]
    return rank(pool,label)

report(f"Server CPU set {mask}. Two unrestricted wrk threads. Chttp uses musl performance and pinned workers. Balanced is an unranked Chttp reference. Diagnostic rows use 24 and 48 connections.")
report("HTTP/1.1 loopback, 2 workers, 96 connections for the four ranked cases. Each JSON handler serializes per request. Native response headers vary. Pipeline latency per batch. None means unavailable.")
report("Top five by geometric mean of four median RPS values qualify. Two 2s heats in reverse order. Three independent 4s finals with alternating order.")
entries = NAMES + ["Balanced"]
random.Random(89).shuffle(entries)
qualified = [n for n in run(entries,2,2,"Qualifying") if n != "Balanced"]
final = run(qualified[:5],3,4,"Final")
if "Chttp" in qualified[5:]:
    trial("Chttp","Profile",99,4)
report("Outside top five: " + ", ".join(qualified[5:]))
report("Unranked (missing, invalid or interrupted): " + ", ".join(unavailable))
(OUT/"unranked.json").write_text(json.dumps(unavailable,indent=2))
if unavailable or len(qualified) != len(NAMES) or "Chttp" not in qualified or len(final)<5:
    raise SystemExit("Incomplete comparison")
