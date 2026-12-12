"""Run lena-nb-5G-scenario on the GLOBE+ baseline with overrides (verification helper)."""
from __future__ import annotations
import csv, os, subprocess, tempfile, shutil
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NS3 = ROOT / "ns-3-dev-ns-3.48"
BIN = Path(os.environ.get("SIMBIN", NS3 / "build/src/lte/examples/ns3.48-lena-nb-5G-scenario-default"))
SCRATCH = Path(os.environ.get("SIMSCRATCH", Path(tempfile.gettempdir()) / "simrun_verify"))

BASE = dict(x.split("=", 1) for x in (
    "appAckDelay=0 appAckMode=echo burstGap=50ms cdrxCycle=256ms cdrxInactivityTimer=100ms "
    "cdrxOnDuration=10ms ceLevel=0 cellSize=500 ciot=1 ctrlErrorFloor=0 dataBlerFloor=0 "
    "dataInactivityTimer=10s edrxCycle=2.56s edt=0 enableCdrx=0 enableEdrx=1 enablePsm=1 "
    "enbDist=500 environment=UMi errorModel=false forceResumeNeighbor=0 lineOfSight=0 numEnb=1 "
    "numUeAppA=1 numUeAppB=0 numUeAppC=0 packetIntervalAppA=1d packetSizeAppA=49 "
    "packetsPerSession=1 ptw=8ms pur=0 purAckAirDelay=4ms rai=1 asRai=1 raiReleaseDelay=10ms "
    "randomSeed=5 retrieveResumeContext=0 sgiDelay=10ms simTime=45s sparsePhyClock=0 "
    "stopFactor=1 t3324=3.5s t3412=5d trafficProfile=single writeKpi=1 worker=5").split())
MODES = {"legacy": ("0", "0", "0"), "ciot": ("1", "0", "0"), "edt": ("1", "1", "0"), "pur": ("1", "0", "1")}


def run(ov: dict, keep: bool = False, timeout: int = 900) -> dict:
    cfg = dict(BASE)
    ov = dict(ov)
    m = ov.pop("mode", None)
    if m:
        cfg["ciot"], cfg["edt"], cfg["pur"] = MODES[m]
    cfg.update({k: str(v) for k, v in ov.items()})
    SCRATCH.mkdir(parents=True, exist_ok=True)
    d = Path(tempfile.mkdtemp(dir=SCRATCH, prefix="r."))
    (d / "src").symlink_to(NS3 / "src")
    cmd = [str(BIN)] + [f"--{k}={v}" for k, v in cfg.items()] + [f"--kpiCsv={d}/kpi.csv"]
    (d / "cmd.txt").write_text(" ".join(cmd))
    try:
        p = subprocess.run(cmd, cwd=d, capture_output=True, text=True, timeout=timeout)
        rc, out = p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        rc, out = 124, "TIMEOUT"
    (d / "out.txt").write_text(out if keep else out[-200000:])
    res = {"rc": rc, "dir": str(d), **{k: v for k, v in ov.items()}, "mode": m or ""}
    try:
        r = list(csv.DictReader(open(d / "kpi.csv")))[-1]
        res.update(E=float(r["mean_energy_spent_J"]), pdr=float(r["pdr"]), fc=r["failure_class"],
                   ra=int(r["ra_success"]), ra_fail=int(r["ra_fail"]), ce0=int(r["ce0"]),
                   ce1=int(r["ce1"]), ce2=int(r["ce2"]))
    except Exception:
        res.update(E=float("nan"), pdr=float("nan"), fc="no_kpi")
    # per-state energy
    try:
        f = next(d.glob("logs/**/*EnergyByState.csv"))
        st = {}
        for row in csv.DictReader(open(f)):
            st[row["state"]] = st.get(row["state"], 0.0) + float(row["energy_J"])
            st[row["state"] + "_s"] = st.get(row["state"] + "_s", 0.0) + float(row["dwell_s"])
        res["states"] = st
    except Exception:
        res["states"] = {}
    try:
        res["mac"] = "".join(open(next(d.glob("logs/**/*MAC.log"))).readlines())
    except Exception:
        res["mac"] = ""
    if rc == 0 and not keep:
        shutil.rmtree(d, ignore_errors=True)
    return res


def run_many(ovs: list[dict], workers: int = 9, keep: bool = False) -> list[dict]:
    with ThreadPoolExecutor(workers) as ex:
        return list(ex.map(run, ovs, [keep] * len(ovs)))
