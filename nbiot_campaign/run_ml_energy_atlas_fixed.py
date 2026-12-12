#!/usr/bin/env python3
"""OFAT + LHS campaign harness for the NB-IoT ML energy recommender.

Phases: smoke | ofat | lhs | stress | all
Writes/resumes: results/campaigns/ml_energy_atlas/raw.csv
Per-run KPI:   results/campaigns/ml_energy_atlas/kpi_{job_id}.csv

Re-run copy for the fixed LENA-NB build (2026-12). Differences from the
original harness (ns3-lena-nb-sim48/run_ml_energy_atlas.py):
  * --out selects a per-campaign directory (default results/campaigns_fixed/ml_energy_atlas);
  * the binary is executed directly with a private working directory per job, so
    concurrent jobs can no longer share a log directory (the scenario names its log
    directory by wall-clock second + worker + seed, and the original harness passed
    worker=seed for every job);
  * per-job logs are deleted after the KPI CSV has been parsed (--keep-logs keeps them).
Job definitions (OFAT/LHS/stress) and job ids are unchanged.

Baseline: docs/nbiot/ml-energy-recommender/BASELINE.md (+ ACK/delay defaults
from OFAT_SCENARIO_LIST.md). Families A–H follow OFAT_SCENARIO_LIST.md.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import random
import shutil
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
NS3 = ROOT / "ns-3-dev-ns-3.48"
OUT = ROOT / "results" / "campaigns_fixed" / "ml_energy_atlas"
RAW = OUT / "raw.csv"
KEEP_LOGS = False


def set_out(path: Path) -> None:
    global OUT, RAW
    OUT = path
    RAW = OUT / "raw.csv"
BINARY = NS3 / "build" / "src" / "lte" / "examples" / "ns3.48-lena-nb-5G-scenario-default"
NS3_WRAPPER = NS3 / "ns3"

TIMEOUT_S = 400
TIMEOUT_LONG_S = 900

MODES = ("legacy", "ciot", "edt", "pur")
PAYLOAD_SIZES = [
    20, 32, 49, 64, 80, 100, 120, 125, 130, 144, 160, 180, 200, 250, 300, 400, 500
]

# Frozen OFAT reference (BASELINE.md + ACK/delay OFAT defaults).
BASELINE: dict[str, Any] = {
    "simTime": "45s",
    "stopFactor": "1",
    "sparsePhyClock": "0",
    "trafficProfile": "single",
    "packetsPerSession": "1",
    "packetSizeAppA": "49",
    "packetIntervalAppA": "1d",
    "numUeAppA": "1",
    "numUeAppB": "0",
    "numUeAppC": "0",
    "cellSize": "500",
    "environment": "UMi",
    "lineOfSight": "0",
    "ceLevel": "0",
    "errorModel": "false",
    "dataBlerFloor": "0",
    "ctrlErrorFloor": "0",
    "numEnb": "1",
    "enbDist": "500",
    "forceResumeNeighbor": "0",
    "retrieveResumeContext": "0",
    "ciot": "1",
    "edt": "0",
    "pur": "0",
    "rai": "1",
    # Rel-14 AS RAI (zero BSR after the last DRB PDU). Effective only with rai=1; without it
    # the NAS RAI in RRC is inert for SDUs above ~97 B, multi-packet sessions and legacy.
    "asRai": "1",
    "dataInactivityTimer": "10s",
    "t3324": "3.5s",
    "t3412": "5d",
    "enableEdrx": "1",
    "enablePsm": "1",
    "edrxCycle": "2.56s",
    "ptw": "8ms",
    "enableCdrx": "0",
    "cdrxCycle": "256ms",
    "cdrxOnDuration": "10ms",
    "cdrxInactivityTimer": "100ms",
    "appAckMode": "echo",
    "appAckDelay": "0",
    "sgiDelay": "10ms",
    "purAckAirDelay": "4ms",
    "raiReleaseDelay": "10ms",
    "burstGap": "50ms",
    "writeKpi": "1",
}

KPI_FIELDS = [
    "pdr",
    "ra_success",
    "ra_fail",
    "mean_energy_spent_J",
    "mean_ra_delay_ms",
    "ul_offered",
    "ul_delivered",
    "failure_class",
    "logdir",
]

CONFIG_FIELDS = sorted(BASELINE.keys()) + ["mode", "seed", "family", "tag"]

_write_lock = threading.Lock()


def apply_mode(cfg: dict[str, Any], mode: str) -> dict[str, Any]:
    """Set exclusive ciot/edt/pur flags for legacy|ciot|edt|pur."""
    out = dict(cfg)
    out["mode"] = mode
    if mode == "legacy":
        out["ciot"], out["edt"], out["pur"] = "0", "0", "0"
    elif mode == "ciot":
        out["ciot"], out["edt"], out["pur"] = "1", "0", "0"
    elif mode == "edt":
        out["ciot"], out["edt"], out["pur"] = "1", "1", "0"
    elif mode == "pur":
        out["ciot"], out["edt"], out["pur"] = "1", "0", "1"
    else:
        raise ValueError(f"unknown mode {mode!r}")
    return out


def baseline_cfg(mode: str = "ciot") -> dict[str, Any]:
    return apply_mode(dict(BASELINE), mode)


def make_job_id(phase: str, family: str, tag: str, seed: int, cfg: dict[str, Any]) -> str:
    """Stable short tag + content hash (resume-safe across reorders)."""
    payload = {
        "phase": phase,
        "family": family,
        "tag": tag,
        "seed": seed,
        **{k: str(cfg.get(k, "")) for k in CONFIG_FIELDS if k in cfg or k in ("mode", "seed")},
    }
    # Include full CLI-relevant knobs for uniqueness.
    for k in sorted(cfg):
        if k.startswith("_"):
            continue
        payload[k] = str(cfg[k])
    digest = hashlib.sha1(
        json.dumps(payload, sort_keys=True, separators=(",", ":")).encode()
    ).hexdigest()[:12]
    safe_tag = tag.replace("/", "_").replace(" ", "_")[:48]
    return f"{phase}_{family}_{safe_tag}_s{seed}_{digest}"


def make_job(
    phase: str,
    family: str,
    tag: str,
    seed: int,
    cfg: dict[str, Any],
    timeout: int = TIMEOUT_S,
) -> dict[str, Any]:
    c = {k: str(v) for k, v in cfg.items()}
    c["randomSeed"] = str(seed)
    c["seed"] = str(seed)
    c["phase"] = phase
    c["family"] = family
    c["tag"] = tag
    jid = make_job_id(phase, family, tag, seed, c)
    c["job_id"] = jid
    c["_timeout"] = str(timeout)
    return c


def expand_seeds(phase: str, family: str, tag: str, seeds: list[int], cfg: dict[str, Any],
                 timeout: int = TIMEOUT_S) -> list[dict[str, Any]]:
    return [make_job(phase, family, tag, s, cfg, timeout) for s in seeds]


# ---------------------------------------------------------------------------
# Job builders
# ---------------------------------------------------------------------------


def build_smoke_jobs(seeds: list[int]) -> list[dict[str, Any]]:
    """~20 quick jobs: modes, size, CE, ack none/echo, mild radio."""
    seed = seeds[0]
    jobs: list[dict[str, Any]] = []

    for mode in MODES:
        for ack in ("echo", "none"):
            cfg = baseline_cfg(mode)
            cfg["appAckMode"] = ack
            jobs.extend(expand_seeds("smoke", "smoke", f"{mode}_ack_{ack}", [seed], cfg))

    for ce in (0, 1, 2):
        cfg = baseline_cfg("ciot")
        cfg["ceLevel"] = str(ce)
        jobs.extend(expand_seeds("smoke", "smoke", f"ciot_ce{ce}", [seed], cfg))

    cfg = baseline_cfg("ciot")
    cfg["errorModel"] = "true"
    cfg["dataBlerFloor"] = "0.1"
    cfg["ctrlErrorFloor"] = "0.05"
    jobs.extend(expand_seeds("smoke", "smoke", "ciot_radio_mild", [seed], cfg))

    cfg = baseline_cfg("pur")
    cfg["rai"] = "0"
    jobs.extend(expand_seeds("smoke", "smoke", "pur_rai0", [seed], cfg))

    cfg = baseline_cfg("ciot")
    cfg["rai"] = "0"
    jobs.extend(expand_seeds("smoke", "smoke", "ciot_rai0", [seed], cfg))

    cfg = baseline_cfg("edt")
    cfg["packetSizeAppA"] = "32"
    jobs.extend(expand_seeds("smoke", "smoke", "edt_sz32", [seed], cfg))

    cfg = baseline_cfg("pur")
    cfg["packetSizeAppA"] = "125"
    jobs.extend(expand_seeds("smoke", "smoke", "pur_sz125", [seed], cfg))

    cfg = baseline_cfg("legacy")
    cfg["errorModel"] = "true"
    cfg["dataBlerFloor"] = "0.1"
    cfg["ctrlErrorFloor"] = "0.05"
    jobs.extend(expand_seeds("smoke", "smoke", "legacy_radio_mild", [seed], cfg))

    # Deduplicate by job_id (baseline overlaps possible).
    seen: set[str] = set()
    unique: list[dict[str, Any]] = []
    for j in jobs:
        if j["job_id"] in seen:
            continue
        seen.add(j["job_id"])
        unique.append(j)
    return unique[:22]


def build_ofat_jobs(seeds: list[int]) -> list[dict[str, Any]]:
    """Families A–H from OFAT_SCENARIO_LIST.md (one parameter at a time)."""
    jobs: list[dict[str, Any]] = []
    # Bulk OFAT uses 2 seeds (catalog default {5,11}).
    ofat_seeds = seeds[:2] if len(seeds) >= 2 else seeds

    def add(family: str, tag: str, cfg: dict[str, Any], timeout: int = TIMEOUT_S) -> None:
        jobs.extend(expand_seeds("ofat", family, tag, ofat_seeds, cfg, timeout))

    # --- A: sending method / RAI ---
    for mode in MODES:
        add("A", f"A1_mode_{mode}", baseline_cfg(mode))
    for mode in MODES:
        for rai in (0, 1):
            cfg = baseline_cfg(mode)
            cfg["rai"] = str(rai)
            add("A", f"A2_{mode}_rai{rai}", cfg)

    # --- B: packet size × mode × RAI ---
    for mode in MODES:
        for rai in (0, 1):
            for sz in PAYLOAD_SIZES:
                cfg = baseline_cfg(mode)
                cfg["rai"] = str(rai)
                cfg["packetSizeAppA"] = str(sz)
                add("B", f"B_{mode}_rai{rai}_sz{sz}", cfg)

    # --- C: ACK / delays ---
    for mode in MODES:
        for ack in ("none", "echo"):
            cfg = baseline_cfg(mode)
            cfg["appAckMode"] = ack
            add("C", f"C1_{mode}_ack_{ack}", cfg)
    for delay in ("0", "50ms", "100ms", "200ms", "500ms", "1s", "2s", "5s"):
        cfg = baseline_cfg("ciot")
        cfg["appAckMode"] = "echo"
        cfg["appAckDelay"] = delay
        add("C", f"C2_appAckDelay_{delay}", cfg)
    for delay in ("1ms", "10ms", "20ms", "50ms", "100ms", "200ms"):
        cfg = baseline_cfg("ciot")
        cfg["appAckMode"] = "echo"
        cfg["sgiDelay"] = delay
        add("C", f"C3_sgiDelay_{delay}", cfg)

    # --- D: radio / geometry / air delays ---
    for mode in MODES:
        for ce in (0, 1, 2):
            cfg = baseline_cfg(mode)
            cfg["ceLevel"] = str(ce)
            add("D", f"D1_{mode}_ce{ce}", cfg)
    for em in ("false", "true"):
        cfg = baseline_cfg("ciot")
        cfg["errorModel"] = em
        if em == "true":
            cfg["dataBlerFloor"] = "0.2"
            cfg["ctrlErrorFloor"] = "0.15"
        add("D", f"D2_errorModel_{em}", cfg)
    for floor in (0, 0.05, 0.1, 0.2, 0.3, 0.4, 0.5):
        cfg = baseline_cfg("ciot")
        cfg["errorModel"] = "true"
        cfg["dataBlerFloor"] = str(floor)
        cfg["ctrlErrorFloor"] = "0.15"
        add("D", f"D3_dataBler_{floor}", cfg)
    for floor in (0, 0.05, 0.1, 0.15, 0.25, 0.35):
        cfg = baseline_cfg("ciot")
        cfg["errorModel"] = "true"
        cfg["dataBlerFloor"] = "0.2"
        cfg["ctrlErrorFloor"] = str(floor)
        add("D", f"D4_ctrlErr_{floor}", cfg)
    for name, dfloor, cfloor in [
        ("ideal", "0", "0"),
        ("mild", "0.1", "0.05"),
        ("knee", "0.3", "0.15"),
        ("harsh", "0.5", "0.25"),
    ]:
        cfg = baseline_cfg("ciot")
        if name == "ideal":
            cfg["errorModel"] = "false"
        else:
            cfg["errorModel"] = "true"
            cfg["dataBlerFloor"] = dfloor
            cfg["ctrlErrorFloor"] = cfloor
        add("D", f"D5_radio_{name}", cfg)
    for cs in (250, 500, 1000, 2000, 5000):
        cfg = baseline_cfg("ciot")
        cfg["cellSize"] = str(cs)
        cfg["ceLevel"] = "0"
        add("D", f"D6_cellSize_{cs}", cfg)
    for env in ("UMi", "UMa"):
        cfg = baseline_cfg("ciot")
        cfg["environment"] = env
        add("D", f"D7_env_{env}", cfg)
    for los in (0, 1):
        cfg = baseline_cfg("ciot")
        cfg["lineOfSight"] = str(los)
        add("D", f"D8_los_{los}", cfg)
    for delay in ("0", "4ms", "10ms", "20ms", "40ms", "80ms"):
        cfg = baseline_cfg("pur")
        cfg["purAckAirDelay"] = delay
        add("D", f"D9_purAckAir_{delay}", cfg)
    for delay in ("0", "10ms", "50ms", "100ms", "200ms"):
        cfg = baseline_cfg("ciot")
        cfg["rai"] = "1"
        cfg["raiReleaseDelay"] = delay
        add("D", f"D10_raiRelease_{delay}", cfg)
    # D11: one UE height class at a time (outdoor / indoor / deep).
    for label, a, b, c in [
        ("outdoor", "1", "0", "0"),
        ("indoor", "0", "1", "0"),
        ("deep", "0", "0", "1"),
    ]:
        cfg = baseline_cfg("ciot")
        cfg["numUeAppA"], cfg["numUeAppB"], cfg["numUeAppC"] = a, b, c
        add("D", f"D11_height_{label}", cfg)

    # --- E: Connected release / cDRX ---
    for rai, suffix in ((0, "E1"), (1, "E1b")):
        for dit in ("2s", "5s", "10s", "20s", "30s", "60s"):
            cfg = baseline_cfg("ciot")
            cfg["rai"] = str(rai)
            cfg["dataInactivityTimer"] = dit
            add("E", f"{suffix}_dit_{dit}_rai{rai}", cfg)
    for en in (0, 1):
        cfg = baseline_cfg("ciot")
        cfg["enableCdrx"] = str(en)
        add("E", f"E2_cdrx_{en}", cfg)
    for cyc in ("256ms", "512ms", "1024ms", "2048ms"):
        cfg = baseline_cfg("ciot")
        cfg["enableCdrx"] = "1"
        cfg["cdrxCycle"] = cyc
        add("E", f"E3_cdrxCycle_{cyc}", cfg)
    for on in ("10ms", "40ms", "80ms"):
        cfg = baseline_cfg("ciot")
        cfg["enableCdrx"] = "1"
        cfg["cdrxOnDuration"] = on
        add("E", f"E4_cdrxOn_{on}", cfg)
    for ina in ("10ms", "50ms", "100ms", "500ms"):
        cfg = baseline_cfg("ciot")
        cfg["enableCdrx"] = "1"
        cfg["cdrxInactivityTimer"] = ina
        add("E", f"E5_cdrxInact_{ina}", cfg)

    # --- F: Idle / PSM / eDRX (lifetime-oriented gate) ---
    def f_base() -> dict[str, Any]:
        cfg = baseline_cfg("ciot")
        cfg["simTime"] = "300s"
        cfg["sparsePhyClock"] = "1"
        cfg["packetIntervalAppA"] = "1d"
        return cfg

    for t in ("0", "3.5s", "30s", "60s", "186min"):
        cfg = f_base()
        cfg["t3324"] = t
        add("F", f"F1_t3324_{t}", cfg, TIMEOUT_LONG_S)
    for t in ("1h", "6h", "24h", "5d", "54d"):
        cfg = f_base()
        cfg["t3412"] = t
        add("F", f"F2_t3412_{t}", cfg, TIMEOUT_LONG_S)
    for en in (0, 1):
        cfg = f_base()
        cfg["enablePsm"] = str(en)
        add("F", f"F3_psm_{en}", cfg, TIMEOUT_LONG_S)
    for en in (0, 1):
        cfg = f_base()
        cfg["enableEdrx"] = str(en)
        add("F", f"F4_edrx_{en}", cfg, TIMEOUT_LONG_S)
    for cyc in ("2.56s", "10.24s", "40.96s", "163.84s", "655.36s"):
        cfg = f_base()
        cfg["edrxCycle"] = cyc
        cfg["ptw"] = "8ms"
        add("F", f"F5_edrxCycle_{cyc}", cfg, TIMEOUT_LONG_S)
    for ptw, cyc in [
        ("8ms", "2.56s"),
        ("40.96ms", "2.56s"),
        ("0.64s", "10.24s"),
        ("2.56s", "40.96s"),
    ]:
        cfg = f_base()
        cfg["edrxCycle"] = cyc
        cfg["ptw"] = ptw
        add("F", f"F6_ptw_{ptw}", cfg, TIMEOUT_LONG_S)
    for iat, label in [
        ("7d", "1per_week"),
        ("1d", "1per_day"),
        ("6h", "4per_day"),
        ("1h", "24per_day"),
    ]:
        cfg = f_base()
        cfg["packetIntervalAppA"] = iat
        add("F", f"F7_iat_{label}", cfg, TIMEOUT_LONG_S)

    # --- G: traffic shape ---
    for n in (1, 2, 3, 5):
        cfg = baseline_cfg("ciot")
        if n == 1:
            cfg["trafficProfile"] = "single"
            cfg["packetsPerSession"] = "1"
        else:
            cfg["trafficProfile"] = "multi"
            cfg["packetsPerSession"] = str(n)
            cfg["burstGap"] = "50ms"
        add("G", f"G1_pps_{n}", cfg)
    for prof in ("single", "multi", "burst"):
        cfg = baseline_cfg("ciot")
        cfg["trafficProfile"] = prof
        if prof == "single":
            cfg["packetsPerSession"] = "1"
        else:
            cfg["packetsPerSession"] = "3"
            cfg["burstGap"] = "50ms"
        add("G", f"G2_profile_{prof}", cfg)
    for gap in ("20ms", "50ms", "100ms", "200ms"):
        cfg = baseline_cfg("ciot")
        cfg["trafficProfile"] = "burst"
        cfg["packetsPerSession"] = "3"
        cfg["burstGap"] = gap
        add("G", f"G3_burstGap_{gap}", cfg)

    # --- H: mobility / procedure ---
    for mode in ("ciot", "pur"):
        cfg = baseline_cfg(mode)
        cfg["numEnb"] = "1"
        cfg["forceResumeNeighbor"] = "0"
        add("H", f"H1_{mode}_home", cfg)
        cfg = baseline_cfg(mode)
        cfg["numEnb"] = "2"
        cfg["enbDist"] = "500"
        cfg["forceResumeNeighbor"] = "1"
        cfg["numUeAppA"] = "2"
        add("H", f"H1_{mode}_neighbor_setup", cfg)
    for retrieve in (0, 1):
        cfg = baseline_cfg("ciot")
        cfg["numEnb"] = "2"
        cfg["enbDist"] = "500"
        cfg["forceResumeNeighbor"] = "1"
        cfg["retrieveResumeContext"] = str(retrieve)
        cfg["numUeAppA"] = "2"
        add("H", f"H2_retrieve_{retrieve}", cfg)
    for n_ue in (1, 5, 20):
        cfg = baseline_cfg("ciot")
        cfg["numUeAppA"] = str(n_ue)
        add("H", f"H3_numUe_{n_ue}", cfg)

    return jobs


def _lhs_unit_row(n: int, dim: int, rng: random.Random) -> list[list[float]]:
    """Classic LHS in [0,1]^dim — n samples."""
    cols: list[list[float]] = []
    for _ in range(dim):
        cuts = [(i + rng.random()) / n for i in range(n)]
        rng.shuffle(cuts)
        cols.append(cuts)
    return [[cols[d][i] for d in range(dim)] for i in range(n)]


def _pick(u: float, choices: list[Any]) -> Any:
    idx = min(int(u * len(choices)), len(choices) - 1)
    return choices[idx]


def _lerp(u: float, lo: float, hi: float) -> float:
    return lo + u * (hi - lo)


def build_lhs_jobs(n_lhs: int, seeds: list[int]) -> list[dict[str, Any]]:
    """Space-filling random / LHS over context×config. One seed for bulk."""
    seed = seeds[0]
    rng = random.Random(20260802 + n_lhs)
    # Dimensions (soft applicability: still sample all, with preferred ranges).
    # 0 mode, 1 size, 2 rai, 3 dit, 4 ce, 5 radio_profile, 6 ack,
    # 7 appAckDelay, 8 sgiDelay, 9 purAck, 10 raiRel, 11 t3324, 12 t3412,
    # 13 edrxCycle, 14 ptw, 15 cdrx_on
    dim = 16
    unit = _lhs_unit_row(n_lhs, dim, rng)
    jobs: list[dict[str, Any]] = []

    sizes_pref = [20, 32, 49, 64, 80, 100, 120, 125, 144, 160, 200, 300, 500]
    dit_vals = ["2s", "5s", "10s", "20s", "30s", "60s"]
    ack_delays = ["0", "50ms", "100ms", "200ms", "500ms", "1s", "2s"]
    sgi_vals = ["1ms", "10ms", "20ms", "50ms", "100ms", "200ms"]
    pur_ack_vals = ["0", "4ms", "10ms", "20ms", "40ms", "80ms"]
    rai_rel_vals = ["0", "10ms", "50ms", "100ms", "200ms"]
    t3324_vals = ["0", "3.5s", "30s", "60s", "186min"]
    t3412_vals = ["1h", "6h", "24h", "5d", "54d"]
    edrx_vals = ["2.56s", "10.24s", "40.96s", "163.84s"]
    ptw_vals = ["8ms", "40.96ms", "0.64s", "2.56s"]
    radio_profiles = [
        ("ideal", "false", "0", "0"),
        ("mild", "true", "0.1", "0.05"),
        ("knee", "true", "0.3", "0.15"),
        ("harsh", "true", "0.5", "0.25"),
    ]

    for i, u in enumerate(unit):
        # Prefer ciot/edt/pur slightly over legacy (soft).
        mode = _pick(u[0] ** 0.85, list(MODES))
        # Prefer mid sizes for edt/pur (soft): mix preferred list with continuous.
        if u[1] < 0.7:
            sz = _pick(u[1] / 0.7, sizes_pref)
        else:
            sz = int(round(_lerp((u[1] - 0.7) / 0.3, 20, 500)))
        rai = 1 if u[2] < 0.65 else 0  # soft prefer RAI on
        dit = _pick(u[3], dit_vals)
        ce = int(_pick(u[4], [0, 0, 1, 2]))  # soft prefer CE0
        rname, em, dfloor, cfloor = _pick(u[5], radio_profiles)
        ack = "echo" if u[6] < 0.55 else "none"
        app_delay = _pick(u[7], ack_delays) if ack == "echo" else "0"
        sgi = _pick(u[8], sgi_vals)
        # Always sample delays; PUR/RAI applicability is soft (still written).
        pur_ack = _pick(u[9], pur_ack_vals)
        rai_rel = _pick(u[10], rai_rel_vals)
        t3324 = _pick(u[11], t3324_vals)
        t3412 = _pick(u[12], t3412_vals)
        edrx = _pick(u[13], edrx_vals)
        ptw = _pick(u[14], ptw_vals)
        # Ensure ptw < edrxCycle roughly by falling back.
        cdrx_on = 1 if u[15] < 0.25 else 0

        cfg = baseline_cfg(mode)
        cfg["packetSizeAppA"] = str(sz)
        cfg["rai"] = str(rai)
        cfg["dataInactivityTimer"] = dit
        cfg["ceLevel"] = str(ce)
        cfg["errorModel"] = em
        cfg["dataBlerFloor"] = dfloor
        cfg["ctrlErrorFloor"] = cfloor
        cfg["appAckMode"] = ack
        cfg["appAckDelay"] = app_delay
        cfg["sgiDelay"] = sgi
        cfg["purAckAirDelay"] = pur_ack
        cfg["raiReleaseDelay"] = rai_rel
        cfg["t3324"] = t3324
        cfg["t3412"] = t3412
        cfg["edrxCycle"] = edrx
        cfg["ptw"] = ptw
        cfg["enableCdrx"] = str(cdrx_on)
        # Soft fix: if ptw not shorter than edrx, clamp ptw to 8ms.
        try:
            # crude string compare fallback already handled by clamp
            if ptw.endswith("s") and edrx.endswith("s"):
                if float(ptw[:-1]) >= float(edrx[:-1]):
                    cfg["ptw"] = "8ms"
        except ValueError:
            cfg["ptw"] = "8ms"

        tag = f"lhs_{i:06d}_{mode}_sz{sz}_{rname}"
        jobs.append(make_job("lhs", "LHS", tag, seed, cfg))

    return jobs


def build_stress_jobs(seeds: list[int]) -> list[dict[str, Any]]:
    """Held-out stress: neighbour, harsh radio, multipacket, midsize (~200)."""
    jobs: list[dict[str, Any]] = []
    stress_seeds = seeds[:2] if len(seeds) >= 2 else seeds

    def add(family: str, tag: str, cfg: dict[str, Any], timeout: int = TIMEOUT_S) -> None:
        jobs.extend(expand_seeds("stress", family, tag, stress_seeds, cfg, timeout))

    # Neighbour / retrieve × modes
    for mode in MODES:
        cfg = baseline_cfg(mode)
        cfg["numEnb"] = "2"
        cfg["enbDist"] = "500"
        cfg["forceResumeNeighbor"] = "1"
        cfg["numUeAppA"] = "2"
        add("neighbor", f"nb_setup_{mode}", cfg)
        cfg = dict(cfg)
        cfg["retrieveResumeContext"] = "1"
        add("neighbor", f"nb_retrieve_{mode}", cfg)

    # Harsh radio × modes × a few sizes
    for mode in MODES:
        for sz in (49, 80, 125, 200):
            cfg = baseline_cfg(mode)
            cfg["packetSizeAppA"] = str(sz)
            cfg["errorModel"] = "true"
            cfg["dataBlerFloor"] = "0.5"
            cfg["ctrlErrorFloor"] = "0.25"
            add("harsh", f"harsh_{mode}_sz{sz}", cfg)

    # Multipacket × modes × RAI
    for mode in MODES:
        for n in (2, 3, 5):
            for rai in (0, 1):
                cfg = baseline_cfg(mode)
                cfg["rai"] = str(rai)
                cfg["trafficProfile"] = "multi"
                cfg["packetsPerSession"] = str(n)
                cfg["burstGap"] = "50ms"
                add("multipacket", f"multi_{mode}_n{n}_rai{rai}", cfg)

    # Mid-size held-out (often weak at 60 s; use 180 s gate)
    for mode in ("edt", "pur", "ciot"):
        for sz in (100, 112, 120, 130, 144):
            for ack in ("echo", "none"):
                cfg = baseline_cfg(mode)
                cfg["packetSizeAppA"] = str(sz)
                cfg["appAckMode"] = ack
                cfg["simTime"] = "180s"
                add("midsize", f"mid_{mode}_sz{sz}_ack_{ack}", cfg, TIMEOUT_LONG_S)

    # CE2 + knee radio held-out
    for mode in MODES:
        for ce in (1, 2):
            cfg = baseline_cfg(mode)
            cfg["ceLevel"] = str(ce)
            cfg["errorModel"] = "true"
            cfg["dataBlerFloor"] = "0.3"
            cfg["ctrlErrorFloor"] = "0.15"
            add("ce_radio", f"ce{ce}_knee_{mode}", cfg)

    # Trim / note: aim ~200 jobs (seed expansion included).
    # With 2 seeds the lists above are ~2*(8+16+24+30+8) ≈ 172; pad mildly.
    while len(jobs) < 200:
        idx = len(jobs)
        mode = MODES[idx % len(MODES)]
        cfg = baseline_cfg(mode)
        cfg["errorModel"] = "true"
        cfg["dataBlerFloor"] = "0.4"
        cfg["ctrlErrorFloor"] = "0.25"
        cfg["packetSizeAppA"] = str(PAYLOAD_SIZES[idx % len(PAYLOAD_SIZES)])
        cfg["rai"] = str(idx % 2)
        add("pad", f"stress_pad_{idx}", cfg)
        if len(jobs) >= 220:
            break

    return jobs[:220]


# Value grids shared by the extended OFAT and the factorial core (every value the LHS draws,
# plus the idle/cDRX/traffic knobs that the LHS holds fixed).
RADIO_PROFILES = [
    ("ideal", "false", "0", "0"),
    ("mild", "true", "0.1", "0.05"),
    ("knee", "true", "0.3", "0.15"),
    ("harsh", "true", "0.5", "0.25"),
]
SWEEP_VALUES: dict[str, list[str]] = {
    "packetSizeAppA": [str(x) for x in PAYLOAD_SIZES],
    "dataInactivityTimer": ["2s", "5s", "10s", "20s", "30s", "60s"],
    "ceLevel": ["0", "1", "2"],
    "appAckMode": ["echo", "none"],
    "appAckDelay": ["0", "50ms", "100ms", "200ms", "500ms", "1s", "2s"],
    "sgiDelay": ["1ms", "10ms", "20ms", "50ms", "100ms", "200ms"],
    "purAckAirDelay": ["0", "4ms", "10ms", "20ms", "40ms", "80ms"],
    "raiReleaseDelay": ["0", "10ms", "50ms", "100ms", "200ms"],
    "t3324": ["0", "3.5s", "30s", "60s", "186min"],
    "t3412": ["1h", "6h", "24h", "5d", "54d"],
    "edrxCycle": ["2.56s", "10.24s", "40.96s", "163.84s"],
    "ptw": ["8ms", "40.96ms", "0.64s", "2.56s"],
    "enableEdrx": ["0", "1"],
    "enablePsm": ["0", "1"],
    "enableCdrx": ["0", "1"],
    "cdrxCycle": ["256ms", "512ms", "1024ms", "2048ms"],
    "cdrxOnDuration": ["10ms", "40ms", "80ms"],
    "cdrxInactivityTimer": ["10ms", "50ms", "100ms", "500ms"],
    "packetsPerSession": ["1", "2", "3", "5"],
    "burstGap": ["20ms", "50ms", "100ms", "200ms"],
    "numUeAppA": ["1", "5", "20"],
}


def build_ofatx_jobs(seeds: list[int]) -> list[dict[str, Any]]:
    """Extended OFAT: every value of every swept knob under all 4 modes x RAI 0/1."""
    jobs: list[dict[str, Any]] = []
    xs = seeds[:2] if len(seeds) >= 2 else seeds
    for mode in MODES:
        for rai in ("0", "1"):
            for knob, vals in SWEEP_VALUES.items():
                for v in vals:
                    cfg = baseline_cfg(mode)
                    cfg["rai"] = rai
                    cfg[knob] = v
                    if knob == "appAckDelay":
                        cfg["appAckMode"] = "echo"
                    if knob in ("cdrxCycle", "cdrxOnDuration", "cdrxInactivityTimer"):
                        cfg["enableCdrx"] = "1"
                    if knob == "packetsPerSession" and v != "1":
                        cfg["trafficProfile"] = "multi"
                    if knob == "burstGap":
                        cfg["trafficProfile"] = "burst"
                        cfg["packetsPerSession"] = "3"
                    if knob == "ptw":
                        cfg["edrxCycle"] = "40.96s"  # keep ptw < cycle for every ptw value
                    tag = f"X_{mode}_rai{rai}_{knob}_{v}"
                    jobs.extend(expand_seeds("ofatx", "X", tag, xs, cfg))
            for rname, em, dfl, cfl in RADIO_PROFILES:
                cfg = baseline_cfg(mode)
                cfg["rai"] = rai
                cfg["errorModel"], cfg["dataBlerFloor"], cfg["ctrlErrorFloor"] = em, dfl, cfl
                jobs.extend(expand_seeds("ofatx", "X", f"X_{mode}_rai{rai}_radio_{rname}", xs, cfg))
    return jobs


def build_fact_jobs(seeds: list[int]) -> list[dict[str, Any]]:
    """Full factorial core: mode x payload x RAI x CE x radio profile."""
    jobs: list[dict[str, Any]] = []
    fs = seeds[:2] if len(seeds) >= 2 else seeds
    for mode in MODES:
        for sz in PAYLOAD_SIZES:
            for rai in ("0", "1"):
                for ce in ("0", "1", "2"):
                    for rname, em, dfl, cfl in RADIO_PROFILES:
                        cfg = baseline_cfg(mode)
                        cfg["packetSizeAppA"] = str(sz)
                        cfg["rai"] = rai
                        cfg["ceLevel"] = ce
                        cfg["errorModel"], cfg["dataBlerFloor"], cfg["ctrlErrorFloor"] = em, dfl, cfl
                        tag = f"F_{mode}_sz{sz}_rai{rai}_ce{ce}_{rname}"
                        jobs.extend(expand_seeds("fact", "FACT", tag, fs, cfg))
    return jobs


def build_phase_jobs(phase: str, seeds: list[int], n_lhs: int) -> list[dict[str, Any]]:
    if phase == "smoke":
        return build_smoke_jobs(seeds)
    if phase == "ofat":
        return build_ofat_jobs(seeds)
    if phase == "lhs":
        return build_lhs_jobs(n_lhs, seeds)
    if phase == "stress":
        return build_stress_jobs(seeds)
    if phase == "ofatx":
        return build_ofatx_jobs(seeds)
    if phase == "fact":
        return build_fact_jobs(seeds)
    if phase == "all":
        return (
            build_smoke_jobs(seeds)
            + build_ofat_jobs(seeds)
            + build_lhs_jobs(n_lhs, seeds)
            + build_stress_jobs(seeds)
        )
    raise ValueError(f"unknown phase {phase!r}")


# ---------------------------------------------------------------------------
# I/O / runner
# ---------------------------------------------------------------------------


def ensure_paths() -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    cmake_bin = ROOT / "cmake" / "CMake.app" / "Contents" / "bin"
    if cmake_bin.is_dir():
        os.environ["PATH"] = str(cmake_bin) + ":" + os.environ.get("PATH", "")


def check_binary() -> None:
    if False and not NS3_WRAPPER.is_file():
        print(
            f"ERROR: ns-3 wrapper not found at {NS3_WRAPPER}\n"
            f"Expected tree: {NS3} (clone/build ns-3.48 with LENA-NB).",
            file=sys.stderr,
        )
        sys.exit(2)
    if not BINARY.is_file():
        print(
            f"ERROR: lena-nb-5G-scenario binary missing:\n  {BINARY}\n"
            f"Build it from {NS3} with:\n"
            f"  ./ns3 build lena-nb-5G-scenario\n"
            f"Then re-run this harness.",
            file=sys.stderr,
        )
        sys.exit(2)



def load_completed_job_ids() -> set[str]:
    if not RAW.is_file():
        return set()
    done: set[str] = set()
    with RAW.open(newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            jid = row.get("job_id", "")
            if jid:
                done.add(jid)
    return done


def raw_fieldnames(sample: dict[str, Any] | None = None) -> list[str]:
    base = [
        "job_id",
        "phase",
        "family",
        "tag",
        "seed",
        "mode",
        "rc",
        "wall_s",
    ]
    cfg_keys = [k for k in CONFIG_FIELDS if k not in base and k != "seed"]
    # Prefer stable order: meta, baseline knobs, KPI.
    knobs = [
        "simTime",
        "stopFactor",
        "sparsePhyClock",
        "trafficProfile",
        "packetsPerSession",
        "packetSizeAppA",
        "packetIntervalAppA",
        "numUeAppA",
        "numUeAppB",
        "numUeAppC",
        "cellSize",
        "environment",
        "lineOfSight",
        "ceLevel",
        "errorModel",
        "dataBlerFloor",
        "ctrlErrorFloor",
        "numEnb",
        "enbDist",
        "forceResumeNeighbor",
        "retrieveResumeContext",
        "ciot",
        "edt",
        "pur",
        "rai",
        "dataInactivityTimer",
        "t3324",
        "t3412",
        "enableEdrx",
        "enablePsm",
        "edrxCycle",
        "ptw",
        "enableCdrx",
        "cdrxCycle",
        "cdrxOnDuration",
        "cdrxInactivityTimer",
        "appAckMode",
        "appAckDelay",
        "sgiDelay",
        "purAckAirDelay",
        "raiReleaseDelay",
        "burstGap",
        "writeKpi",
        "randomSeed",
    ]
    fields = base + knobs + KPI_FIELDS
    if sample:
        for k in sample:
            if k.startswith("_"):
                continue
            if k not in fields:
                fields.append(k)
    # drop unused
    _ = cfg_keys
    return fields


def append_row(row: dict[str, Any]) -> None:
    fields = raw_fieldnames(row)
    with _write_lock:
        new_file = not RAW.is_file()
        if not new_file:
            # If schema grew, rewrite header only when empty — keep append-compatible.
            with RAW.open(newline="") as f:
                existing = f.readline()
            if existing:
                # Use existing header order for append.
                header = next(csv.reader([existing]))
                fields = header
        with RAW.open("a", newline="") as f:
            w = csv.DictWriter(f, fieldnames=fields, extrasaction="ignore")
            if new_file:
                w.writeheader()
            w.writerow({k: row.get(k, "") for k in fields})


def parse_kpi(kpi: Path) -> dict[str, str]:
    if not kpi.is_file():
        return {}
    rows = list(csv.DictReader(kpi.open(newline="")))
    if not rows:
        return {}
    src = rows[-1]
    canon = {f.lower(): f for f in KPI_FIELDS}
    out: dict[str, str] = {}
    for key, val in src.items():
        kl = key.lower()
        if kl in canon:
            out[canon[kl]] = val
        elif "energy" in kl and "spent" in kl:
            out["mean_energy_spent_J"] = val
        elif "ra_success" in kl:
            out["ra_success"] = val
        elif "ra_fail" in kl:
            out["ra_fail"] = val
        elif "ra_delay" in kl:
            out["mean_ra_delay_ms"] = val
        elif "ul_offered" in kl:
            out["ul_offered"] = val
        elif "ul_delivered" in kl:
            out["ul_delivered"] = val
        elif "failure" in kl:
            out["failure_class"] = val
        elif kl == "logdir":
            out["logdir"] = val
    return out


def cfg_to_ns3_args(job: dict[str, Any]) -> tuple[list[str], Path]:
    skip = {
        "job_id",
        "phase",
        "family",
        "tag",
        "seed",
        "mode",
        "rc",
        "wall_s",
        "_timeout",
        "failure_class",  # outcome, not CLI
    }
    skip |= set(KPI_FIELDS)
    # Always pass full config (including ceLevel / ACK / SGi / eDRX / PSM knobs).
    # Do not omit "unsupported" flags — binary must match this tree after build.
    args = []
    for k in sorted(job):
        if k in skip or k.startswith("_"):
            continue
        args.append(f"--{k}={job[k]}")
    kpi = OUT / "kpi" / f"kpi_{job['job_id']}.csv"
    args.append(f"--kpiCsv={kpi}")
    args.append(f"--worker={job['seed']}")
    return args, kpi


def run_subprocess(cmd: list[str], timeout: float, cwd: Path) -> tuple[int, str, float]:
    t0 = time.time()
    try:
        p = subprocess.run(
            cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout, check=False
        )
        return p.returncode, (p.stdout or "") + (p.stderr or ""), time.time() - t0
    except subprocess.TimeoutExpired as e:
        return 124, f"TIMEOUT\n{e}", time.time() - t0


def run_one(job: dict[str, Any]) -> dict[str, Any]:
    timeout = int(job.get("_timeout", TIMEOUT_S))
    args, kpi = cfg_to_ns3_args(job)
    if kpi.exists():
        try:
            kpi.unlink()
        except OSError:
            pass
    kpi.parent.mkdir(parents=True, exist_ok=True)
    jobdir = OUT / "jobs" / job["job_id"]
    jobdir.mkdir(parents=True, exist_ok=True)
    # The AMC tables are opened relative to the working directory (src/lte/csv/...).
    if not (jobdir / "src").exists():
        (jobdir / "src").symlink_to(NS3 / "src")
    cmd = [str(BINARY)] + args
    rc, out, wall = run_subprocess(cmd, timeout, jobdir)
    if rc != 0:
        (jobdir / "console.txt").write_text(out[-20000:])
    row = {k: v for k, v in job.items() if not k.startswith("_")}
    row["rc"] = rc
    row["wall_s"] = round(wall, 3)
    for f in KPI_FIELDS:
        row.setdefault(f, "")
    k = parse_kpi(kpi)
    row.update(k)
    if rc == 0 and not KEEP_LOGS:
        shutil.rmtree(jobdir, ignore_errors=True)
    print(
        f"[{row.get('phase')}/{row.get('family')}] {row.get('tag')} "
        f"s{row.get('seed')} rc={rc} E={row.get('mean_energy_spent_J', '')} "
        f"PDR={row.get('pdr', '')} wall={row['wall_s']:.1f}s",
        flush=True,
    )
    append_row(row)
    return row


def summarize(rows: list[dict[str, Any]], completed_before: set[str]) -> None:
    # Re-read full RAW for end-of-run counts.
    all_rows: list[dict[str, Any]] = []
    if RAW.is_file():
        with RAW.open(newline="") as f:
            all_rows = list(csv.DictReader(f))
    by_phase: dict[str, list[dict[str, Any]]] = {}
    for r in all_rows:
        by_phase.setdefault(r.get("phase", "?"), []).append(r)
    print("\n=== ml_energy_atlas summary ===", flush=True)
    print(f"raw: {RAW}", flush=True)
    print(f"skipped (already done): {len(completed_before)}", flush=True)
    print(f"ran this invoke: {len(rows)}", flush=True)
    for phase in sorted(by_phase):
        subset = by_phase[phase]
        ok = sum(1 for r in subset if str(r.get("rc")) == "0")
        print(f"  phase={phase:7s}  n={len(subset):6d}  rc==0={ok:6d}", flush=True)
    ok_all = sum(1 for r in all_rows if str(r.get("rc")) == "0")
    print(f"  TOTAL           n={len(all_rows):6d}  rc==0={ok_all:6d}", flush=True)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description="NB-IoT ML energy atlas campaign harness")
    p.add_argument(
        "--phase",
        choices=("smoke", "ofat", "lhs", "stress", "ofatx", "fact", "all"),
        default="smoke",
        help="Campaign phase to queue",
    )
    p.add_argument("--workers", type=int, default=4, help="ThreadPool workers")
    p.add_argument("--n-lhs", type=int, default=100_000, help="LHS sample count")
    p.add_argument(
        "--seeds",
        type=int,
        nargs="+",
        default=[5, 11],
        help="Seeds (OFAT/stress use up to 2; LHS uses first)",
    )
    p.add_argument(
        "--limit",
        type=int,
        default=0,
        help="Optional max jobs to run this invoke (0 = no limit)",
    )
    p.add_argument("--out", type=Path, default=None, help="Campaign output directory")
    p.add_argument("--keep-logs", action="store_true")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    global KEEP_LOGS
    KEEP_LOGS = args.keep_logs
    if args.out is not None:
        set_out(args.out.resolve())
    ensure_paths()
    check_binary()

    jobs = build_phase_jobs(args.phase, args.seeds, args.n_lhs)
    done = load_completed_job_ids()
    pending = [j for j in jobs if j["job_id"] not in done]
    if args.limit and args.limit > 0:
        pending = pending[: args.limit]

    done_in_phase = sum(1 for j in jobs if j["job_id"] in done)
    print(
        f"phase={args.phase} queued={len(jobs)} resume_done={done_in_phase} "
        f"pending={len(pending)} workers={args.workers} n_lhs={args.n_lhs} "
        f"seeds={args.seeds}",
        flush=True,
    )
    print(f"resume: {done_in_phase}/{len(jobs)} jobs already in {RAW}", flush=True)

    if not pending:
        print("Nothing to run.", flush=True)
        summarize([], done)
        return 0

    rows: list[dict[str, Any]] = []
    with ThreadPoolExecutor(max_workers=max(1, args.workers)) as ex:
        futs = {ex.submit(run_one, j): j for j in pending}
        for fut in as_completed(futs):
            job = futs[fut]
            try:
                rows.append(fut.result())
            except Exception as e:
                err = {
                    k: v for k, v in job.items() if not k.startswith("_")
                }
                err["rc"] = 1
                err["wall_s"] = 0
                for f in KPI_FIELDS:
                    err.setdefault(f, "")
                err["failure_class"] = f"harness_exception:{e}"
                print(f"FAIL {job.get('job_id')}: {e}", flush=True)
                append_row(err)
                rows.append(err)

    summarize(rows, done)
    return 0


if __name__ == "__main__":
    sys.exit(main())
