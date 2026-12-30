"""Build the pinned OpenBench SF19 opponent without the single-partition LTO link."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from pathlib import Path
from zipfile import ZipFile
import io
import os
import platform
import subprocess
import sys
import urllib.request

REV = "f773dc8ba11c2dca2ef432405630d94adebdfb50"
ZIP_SHA = "a36bf84c8b3cd7a46f95cf169c5b0d71e981e7541019d73a5752f8bc83004430"
NET_SHA = "1a298aa575a085434d29027978dc36867fe9c5bcea9376654b7a8eba1e52dfc2"
compiler, exe, network = sys.argv[1:]
windows = os.name == "nt" or "mingw" in compiler
out = Path(exe).resolve()
if windows and out.suffix.lower() != ".exe":
    out = Path(str(out) + ".exe")
net = Path(network).read_bytes()
if sha256(net).hexdigest() != NET_SHA:
    sys.exit("Wrong Stockfish 19 network")
archive = Path("stockfish-" + REV + ".zip")
if archive.exists():
    data = archive.read_bytes()
else:
    with urllib.request.urlopen("https://codeload.github.com/AndyGrant/Stockfish/zip/" + REV, timeout=20) as f:
        data = f.read()
if sha256(data).hexdigest() != ZIP_SHA:
    sys.exit("Wrong Stockfish source archive")
work = Path("build") / out.name
with ZipFile(io.BytesIO(data)) as z:
    z.extractall(work)
src = work / ("Stockfish-" + REV) / "src"
(src / "nn-1a298aa575a0.nnue").write_bytes(net)
flags = "-std=c++17 -fno-exceptions -O2 -DNDEBUG -DIS_64BIT -DUSE_POPCNT -pthread".split()
link = ["-pthread"]
if windows or platform.machine().lower() in ("x86_64", "amd64"):
    flags += "-DARCH=x86-64-avx2 -mavx2 -mpopcnt -DUSE_AVX2 -DUSE_SSE41 -DUSE_SSSE3 -DUSE_SSE2".split()
else:
    flags += "-DARCH=apple-silicon -march=armv8.2-a+dotprod -DUSE_NEON=8 -DUSE_NEON_DOTPROD".split()
if "clang" in compiler or (sys.platform == "darwin" and not windows):
    flags.append("-fconstexpr-steps=500000000")
else:
    flags.append("-fconstexpr-ops-limit=500000000")
if windows:
    flags += ["-include", "iterator", '-DINCBIN_OUTPUT_SECTION=".rdata"', "-DNOMINMAX"]
    link += ["-static", "-Wl,--stack,16777216"]
elif sys.platform.startswith("linux"):
    link += ["-lrt", "-latomic"]
sources = sorted(p.relative_to(src) for p in src.rglob("*.cpp") if "universal" not in p.relative_to(src).parts)
if len(sources) != 26:
    sys.exit(f"Unexpected Stockfish source list: {sources}")
def compile_one(path):
    obj = path.with_suffix(".o")
    subprocess.run([compiler, *flags, "-c", str(path), "-o", str(obj)], cwd=src, check=True)
    return str(obj)
jobs = min(int(os.environ.get("SF_BUILD_JOBS", "12")), os.cpu_count() or 1)
print("Stockfish", REV, "no LTO,", jobs, "compile jobs", flush=True)
with ThreadPoolExecutor(max_workers=jobs) as pool:
    objects = list(pool.map(compile_one, sources))
subprocess.run([compiler, *objects, *link, "-o", str(out)], cwd=src, check=True)
