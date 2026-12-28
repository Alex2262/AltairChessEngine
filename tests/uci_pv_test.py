"""Run with python3 tests/uci_pv_test.py ./Altair after a normal build."""

from pathlib import Path
import subprocess
import sys
import threading


# With bundled Ceres these node limits stop a retry after a new move failed high.
# Check the UCI contract, not a specific move or score that might change later.
CASES = (
    (40960, "r1bq1rk1/pp1n1pp1/2pb1n1p/6B1/2BP4/2NQ1N1P/PP3PP1/R4RK1 w - - 0 14"),
    (40960, "r2q1rk1/1b3p2/p1p2p2/1p3Np1/3P4/1Q5P/PP3PP1/R4RK1 w - - 8 27"),
    (8192, "8/pR4pk/1b2p3/2p3p1/N1p5/7P/PP1r2P1/6K1 b - - 2 31"),
    (2048, "5rk1/pp4pp/4p3/2R3Q1/3n4/2q4r/P1P2PPP/5RK1 b - - 1 23"),
)


def check_search(engine, nodes, fen):
    print(f"ucinewgame\nposition fen {fen}\ngo nodes {nodes}", file=engine.stdin, flush=True)
    primary = None
    for line in engine.stdout:
        words = line.split()
        if words[:1] == ["bestmove"]:
            if primary != words[1]:
                raise AssertionError(f"{fen} at {nodes} nodes: PV starts {primary}, got {line.strip()}")
            return
        if words[:1] != ["info"] or "pv" not in words:
            continue
        if "multipv" in words and words[words.index("multipv") + 1] != "1":
            continue
        move = words[words.index("pv") + 1]
        if "upperbound" in words and move != primary:
            raise AssertionError(f"Fail-low changed the primary move: {line.strip()}")
        primary = move
    raise RuntimeError("Engine exited or timed out before bestmove")


def main(binary):
    with subprocess.Popen([binary], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as engine:
        timer = threading.Timer(30, engine.kill)
        timer.start()
        try:
            print("uci", file=engine.stdin, flush=True)
            for line in engine.stdout:
                if line.strip() == "uciok":
                    break
            for count in (1, 3):
                print(f"setoption name MultiPV value {count}", file=engine.stdin)
                for nodes, fen in CASES:
                    check_search(engine, nodes, fen)
            print("quit", file=engine.stdin, flush=True)
            if engine.wait() != 0:
                raise RuntimeError("Engine did not exit cleanly")
        finally:
            timer.cancel()
            if engine.poll() is None:
                engine.kill()
    print("UCI primary PV and bestmove agree in single and MultiPV searches.")


if __name__ == "__main__":
    main(Path(sys.argv[1] if len(sys.argv) > 1 else "Altair").resolve())
