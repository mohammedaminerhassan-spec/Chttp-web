"""Measure identical release servers sequentially on one GitHub Actions host."""
import http.client
import os
from pathlib import Path
import re
import statistics
import subprocess
import time

out = Path("measurements")
out.mkdir(exist_ok=True)
base = "http://127.0.0.1:18300"
values = {}


def memory(pid):
    fields = Path(f"/proc/{pid}/status").read_text()
    return [int(re.search(fr"{key}:\s+(\d+)", fields)[1]) for key in ("VmRSS","VmHWM")]


def latency(raw, label):
    match = re.search(r"(?m)^[ \t]*" + label + r"[ \t]+([0-9.]+)(us|ms|s|ns)\b", raw)
    if not match:
        return None
    return float(match[1]) * dict(us=1,ms=1000,s=1e6,ns=.001)[match[2]] or None


def run(mode, trial, workers, routes=False):
    env = dict(os.environ, PORT="18300", THREADS=str(workers), HTTP_HEADERS="1")
    if routes:
        env.update(ROUTE_SET="1",SHORT_ROUTES="1")
    server = subprocess.Popen([mode+"/bench_chttp"], env=env)
    try:
        for _ in range(80):
            assert server.poll() is None
            conn = http.client.HTTPConnection("127.0.0.1",18300,timeout=4)
            try:
                conn.connect()
                break
            except ConnectionRefusedError:
                time.sleep(.05)
        else:
            raise RuntimeError("server startup timeout")
        checks = [("/plaintext",b"Hello, World!"),("/json",b'{"message":"Hello, World!"}')]
        if routes:
            checks.extend((f"/r/{i}",str(i).encode()) for i in range(1000,1512))
        for path,expected in checks:
            conn.request("GET",path)
            response = conn.getresponse()
            assert response.status == 200 and response.read() == expected, path
            assert response.getheader("Date") and response.getheader("Server")
        conn.close()
        idle = memory(server.pid)[0]
        subprocess.run(["wrk","-t2","-c32","-d1s",base+"/plaintext"],check=True,stdout=subprocess.DEVNULL)
        if routes:
            cases = [("routes",96,2),("routes16",96,2)]
        else:
            cases = [("plaintext",n,2) for n in (8,32,64,96)]
            cases += [("json",32,2),("json",96,2),("plaintext",48,3),("plain16",96,2)]
        for kind,n,clients in cases:
            args = ["wrk",f"-t{clients}",f"-c{n}","-d3s","--latency"]
            if routes:
                args += ["-s","benchmarks/arena/routes.lua",base+"/","--",
                         "16" if kind=="routes16" else "1","short"]
            elif kind=="plain16":
                args += ["-s","benchmarks/arena/pipeline.lua",base+"/plaintext"]
            else:
                args.append(base+"/"+kind)
            raw = subprocess.check_output(args,text=True,timeout=15,stderr=subprocess.STDOUT)
            tag = f"{mode}-{workers}-{clients}-{kind}-{n}"
            (out/f"{tag}-{trial}.txt").write_text(raw)
            assert "Socket errors:" not in raw and "Non-2xx" not in raw and server.poll() is None, raw
            rate = float(re.search(r"Requests/sec:\s+([\d.]+)",raw)[1])
            assert rate > 0
            row = [rate,latency(raw,"Latency"),latency(raw,"99%"),idle,memory(server.pid)[1]]
            print("DATA",tag,trial,*row)
            values.setdefault(tag,[]).append(row)
    finally:
        server.terminate()
        try:
            server.wait(timeout=4)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()


if __name__ == "__main__":
    modes = ["control","balanced","performance"]
    for trial in range(2):
        for mode in (modes if trial == 0 else modes[::-1]):
            run(mode,trial,2)
            run(mode,trial,2,True)

    with open(os.environ["GITHUB_STEP_SUMMARY"],"a") as report:
        print("Two 3s trials in reverse order. Row key is mode-workers-clients-case-connections. "
              "Latency in us per request or per batch for x16. RSS in KiB after probes and process high-water so far.",file=report)
        print("\n| Layout | RPS | Mean | p99 | Idle | Peak |\n|---|---:|---:|---:|---:|---:|",file=report)
        for key,rows in sorted(values.items()):
            cells = [str(round(statistics.mean(v) if i<3 else max(v),2)) if all(v) else "n/a"
                     for i,v in enumerate(zip(*rows))]
            line = "| " + " | ".join([key]+cells) + " |"
            print(line)
            print(line,file=report)
