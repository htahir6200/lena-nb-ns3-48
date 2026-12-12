# GLOBE+ energy atlas: data trace, mechanism checks and simulator fixes (2026-12-08)

Paper: "GLOBE+: Learning Constrained NB-IoT Configurations from an Energy Atlas of Short-Data
Features and Radio Stress" (`docs/nbiot/papers/globe-plus-2026`).
Simulator: `ns-3-dev-ns-3.48` in this worktree (LENA-NB, scenario `src/lte/examples/lena-nb-5G-scenario.cc`).
Verification scripts: `nbiot_campaign/verify/simrun.py` (runs the GLOBE+ baseline with overrides,
returns energy, PDR, energy-by-state dwell and MAC events).

## 1. How the old atlas was produced

* Harness `nbiot_campaign/run_ml_energy_atlas.py`, binary built 2026-10 (before the fallback fixes),
  phases smoke 17, OFAT 592, LHS 100 000, stress 200 (100 809 rows), ~1.3 s per run.
* Baseline: 45 s, one UE, one 49 B UL packet, CE0, ideal radio, RAI on, DIT 10 s, T3324 3.5 s,
  eDRX 2.56 s / PTW 8 ms, PSM on, echo ACK, 1 ms PHY clock. The F family (idle timers) uses a
  300 s run with the sparse PHY clock.
* Training (`train_globe_plus_tuned.py`) adds 283 rows from the old Sensors fallback campaign.

### 1.1 Harness bug: concurrent runs shared one log directory

The scenario names its log directory `logs/test/<nUE>_<simTime>_<ciot>_<edt>_<pur>_<rai>/<time to the
second>_<worker>_<seed>_` relative to the working directory. The old harness ran every job from the
same directory and passed the seed as the worker id (5 for all LHS jobs), so jobs with the same mode,
RAI and start second wrote into the same files. 47 326 rows (46 746 LHS) shared a directory with 1-5
other runs; 16 813 single-UE, single-packet rows report two or more RA successes.

Affected: RA counters and `failure_class` (it uses raSuccess / raFail). Energy comes from the last
line written and is mostly but not always the run's own. PDR comes from in-memory counters and is
unaffected. Fix: `run_ml_energy_atlas_fixed.py` runs each job in its own directory
(`OUT/jobs/<job_id>`, removed after a clean exit) and writes results to `results/campaigns_fixed/`.

### 1.2 Aborted runs on the fixed tree
`results/campaigns_fixed/aborted_run1` is a partial run. It was stopped because the binary was rebuilt
while it ran. `aborted_run2` is a full run up to about 1,300 LHS jobs on the build with 3.1-3.16. Its
42 non-zero exits (asserts and time-outs in neighbour-cell EDT/PUR, EDT with an early echo reply,
CE2 with large SDUs) led to 3.18-3.22. All 42 jobs finish with rc 0 and full delivery on the final
build. Neither run is used for the atlas.

## 2. Which fallback-paper fixes change GLOBE+ data

Old-vs-new OFAT on the fixed build (`results/probe/ofat1`, before the fixes in section 3):

| Fix (NBIOT_FALLBACK_TRACE_FINDINGS.md) | Effect on GLOBE+ rows |
|---|---|
| eNB PHY expected-TB clearing | 100-130 B, 250 B, 500 B rows with PDR 0 now deliver (PDR 1) |
| EDT TBS / spike | EDT 64/80 B: 2.31 J -> 0.033 J; the mid-size EDT excursion disappears |
| PUR error model | PUR now pays its NPUSCH and ACK window: 0.011 -> 0.022 J at CE0 |
| Delivery counting | PUR ACK-air 80 ms PDR 2 -> 1 |
| startGuard (session truncation) | long DIT with RAI off: E1 DIT 60 s 1.47 -> 2.17 J |
| Burst flush | multi-packet PDR 0.2-0.33 -> 1 |
| C-RNTI leak | 5/20 UEs: 0.11 -> 0.044 J |
| CE2 RSRP fallback | CIoT CE2 1.17 -> 0.52 J |
| Error floors (D2-D4) | PDR 0 at nearly every floor -> PDR 1 at ~0.65 J |
| RAI serialisation | NAS RAI is inert for SDUs above ~97 B, multi-packet and legacy (0.545 J); with Rel-14 AS RAI (`asRai=1`) these cost 0.047-0.058 J. The new campaign sets `asRai=1` in the baseline (effective only when `rai=1`). |

## 3. New simulator bugs found and fixed

### 3.1 Lost DCI (DTX) was never recovered
Under a control-error floor a lost N0 (UL grant) or N1 (DL assignment) produced no HARQ feedback at
the eNB, so no retransmission was scheduled. The eNB stayed in CONNECTION_RESUME, where the
data-inactivity timer is not armed, until RLC t-PollRetransmit (25 s): 1.2-1.9 J outliers.
Fix (`lte-enb-mac.cc/.h`): after each N0/N1 the eNB checks, 5 ms after the expected NPUSCH / HARQ-ACK
end, whether feedback or the PDU arrived. If not: UL is re-granted as new data
(`ScheduleUlRlcBufferReq`, max 3), DL is retransmitted (`TriggerDlHarqRetxNb`, max 4).
Knee profile, 10 seeds: all PDR 1 at 0.044-0.114 J.

### 3.2 Spurious DTX after RRC release
The release reaches the UE through the RRC SAP before the MAC sends its NPDSCH, so the UE is already
suspended and the DTX check fired 4 DL + 3 UL times per session on a clean link. Fix: the eNB RRC
tells the MAC when a UE is suspended (`SetUeSuspendedNb`, `lte-enb-cmac-sap.h`, `lte-enb-rrc.cc`);
the DTX checks skip suspended UEs. Clean CE0/1/2 x 4 modes: zero DTX events, energy unchanged.
The UE HARQ-ACK now carries the RNTI bound at reception (`SendHarqAckResponseForRnti`).

### 3.3 Sparse PHY clock: eDRX and PSM never entered (F family)
The UE MAC applied eDRX/PSM entry and started paging-occasion (PO) listening on the next 1 ms tick,
which the sparse clock pauses. With `sparsePhyClock=1` the UE stayed in CONNECTED_IDLE, `edrxCycle`
and `ptw` had no effect and `t3324=0` was not immediate PSM. The flag then fired stale on the first
tick after the next wake-up and billed the random-access wait as PSM sleep.
Fix (`lte-ue-mac.cc`): `NotifyEdrx` / `NotifyPsm` act immediately (stop search-space accounting,
start or stop PO listening); the RRC sets the energy state; random access stops the PO schedule.

### 3.4 A late MAC "back to idle" event pulled a suspended UE out of sleep
The MAC schedules RRC_CONNECTED_IDLE a few ms ahead (end of NPRACH, NPUSCH F2, NPDSCH). When the
release arrives in between, that event overwrote SUSPENDED_EDRX / SUSPENDED_PSM.
Fix (`LteUeRrc::DoNotifyEnergyState`): while the RRC is in IDLE_SUSPEND_EDRX / PSM (and not in a PUR
exchange), CONNECTED_IDLE maps to the suspend state.

### 3.5 eDRX off and PSM off: continuous NPDCCH monitoring
With both disabled the UE was never released to idle; it kept monitoring the connected-mode search
space: 1.72 J in 45 s (20.5 s at NPDCCH power). Fix: it enters idle with ordinary paging DRX at
`PagingCycle` (`EnterIdleSuspend`, `GetSuspendEnergyState`, PSM-timer path): 0.139 J.

### 3.6 Post-PSM MIB-NB reacquisition billed until the next NPRACH occasion
The DL dwell after PSM is meant to be `MibAcquireDuration` (80 ms). When the MIB arrived early, the
timer was cancelled and the UE stayed at NPDSCH power until the next energy event, usually the
NPRACH occasion (~156 ms). Fix: the dwell ends at wake + 80 ms (`EndMibAcquireDwell`).
Effect: about -6 mJ on every PSM wake-up (baseline 0.0437 -> 0.0379 J).

### 3.7 PUR cost did not depend on coverage
The PUR grant used a fixed 16 ms NPUSCH at CE0, CE1 and CE2. In addition, the forced CE level is
applied only in random access, which PUR skips, so a PUR UE always reported CE0.
Fix: `GetCoverageEnhancementLevel` honours `ForcedCeLevel`; the PUR airtime is taken from the NPUSCH
AMC at the representative MCL of the CE level, as for Msg3/EDT, for the actual TBS
(`ExecutePurUlTransmission`). 49 B PUR: CE0 0.025 J, CE1 0.31 J, CE2 0.47 J (was 0.022 J at all).

### 3.8 A forced CE level applied only to random access
`ceLevel=1/2` forces the NPRACH resource, and Msg3/EDT are sized at the CE representative MCL
(154/164 dB). Connected-mode grants and DCI repetitions, however, followed the RSRP the UE reports,
which in this scenario is always a CE0-class link. A "CE1" CIoT session therefore sent its data at
CE0 cost while EDT (and PUR after 3.7) paid CE1 repetitions: EDT and PUR looked costlier than CIoT at
CE1/CE2. Fix: eNB MAC attribute `NbCeLinkFromAccess` (set by the scenario when `ceLevel >= 0`); the
scheduler records the CE level of each UE's random access and, for CE1/CE2, sizes every grant for at
least the representative MCL of that level (`nb-iot-scheduler.cc`). CE0 and auto-CE runs are
unchanged. 49 B, CE1: CIoT 0.098 -> 0.321 J, legacy 0.112 -> 0.353 J, EDT 0.280 J, PUR 0.315 J;
CE2: CIoT 0.397 -> 0.850 J, legacy 1.40 J, EDT 0.776 J, PUR 0.465 J. 200 B: CE1 0.60 J, CE2 2.10 J.

### 3.9 cDRX inactivity timer restarted by every search space
`drx-InactivityTimer` was re-armed on every return to CONNECTED_IDLE, including the end of every
search-space period. Any timer longer than that period never expired, so cDRX only worked with a
10 ms timer. Fix: the timer restarts only after NPUSCH/NPDSCH activity (TS 36.321 5.7).
RAI off, DIT 20 s: no cDRX 1.008 J; cDRX 256 ms/10 ms/100 ms 0.222 J; 2048 ms cycle 0.172 J;
80 ms on-duration 0.426 J; 500 ms timer 0.238 J (all were 1.008 J before, except the 10 ms timer).

### 3.10 Missing AMC tables crashed silently
`NbiotAmc` opens its CSV tables relative to the working directory; run elsewhere it segfaulted.
Fix: `NS_ABORT_MSG_IF` with the file names (`nb-iot-amc.cc`). The fixed harness links `src` into each
job directory.

### 3.11 AS RAI and NAS RAI were set while more SDUs of the session were still queued
The last-PDU tag (AS RAI, zero BSR) and the NAS RAI flag were set whenever the RLC/RRC queue was
empty at that instant. With a burst or multi-packet session the next SDU arrived a few ms later, after
the UE had already asked to be released. This led to lost packets, or to the eNB assert
`ConnectionRejectedTimeout in unexpected state INITIAL_RANDOM_ACCESS` (burst 3 x 200 ms, asRai=1).
Fix: the session application tags every SDU except the last one with `NbIotMoreDataTag`
(`nb-iot-rai-tag.h`). RLC AM, Msg5 and PUR set RAI only when no such tag is present.

### 3.12 Stand-alone BSR never reached the NB-IoT scheduler
The NB scheduler learnt UL demand only from the BSR piggybacked on a UL MAC PDU. A stand-alone BSR
control message went to the LTE scheduler, which is unused for NB-IoT. A packet that arrived after the
last UL grant therefore waited until the inactivity timer released the UE, and was lost (multi 5 x
200 ms: 4/5 delivered). Fix: `LteEnbMac::ReceiveBsrMessage` forwards the NB BSR to
`NbiotScheduler::ScheduleUlRlcBufferReq`, as long as the UE is connected and not suspended and no
UL HARQ grant is outstanding.

### 3.13 Payload-less DL HARQ retransmission loop
A NACK for a DL TB with no stored MAC PDU (for example an RRC message sent before the HARQ store
existed) triggered another retransmission every time. Fix: give up after `m_nbDlDtxMaxRetx` (4)
retransmissions, or at once if no payload is stored; then clear the NACK state.

### 3.14 A 7-byte DL grant was never used (empty NPDSCH every 32 ms)
The eNB MAC passes a TX opportunity to RLC only if more than 7 bytes are left (`bytesforallLc > 7`),
while 7 bytes is the documented minimum and the scheduler's smallest TBS is 56 bits = 7 bytes. When
2 bytes of RLC data remained (the segment tail of a multi-packet session), the scheduler granted
56 bits again and again, the MAC sent nothing, and the remainder was rescheduled. The UE received
an N1 DCI, monitored the NPDSCH and sent an HARQ ACK every 32 ms, and each N1 restarted the data
inactivity timer. The UE then stayed connected until the end of the run: about 3.0 J instead of
0.54 J (legacy, RAI off, 2-5 packets per session). Fix: `>= 7` (`lte-enb-mac.cc`). This affects every
multi-packet and burst row of the old atlas when RAI is off.

### 3.15 EDT dropped every SDU after the first in a session
After `RRCEarlyDataComplete` the UE removed the sent SDU and went back to suspend. SDUs queued while
the EDT procedure ran stayed in the buffer with no new access. PDR was 1/n (20 ms gap) or
(n-1)/n (200 ms gap). Fix (`LteUeRrc::DoRecvRrcEarlyDataCompleteNb`): if SDUs remain, start a new
access at once, with EDT if the next SDU fits the EDT TBS and resume otherwise. Model choice: one EDT
per SDU. Rel-15 also lets the eNB move the UE to connected in Msg4; that is not modelled.

### 3.16 Uninitialised UE CE level
`LteUeMac::m_CeLevel` was written only when random access chose a CE level. An Energy.log line written
before that, or a PUR transmission, read an uninitialised enum. Under ASan's malloc fill it printed
as a huge integer, and the scenario's KPI parser threw `std::out_of_range` (`stoi`) at the end of a
20-UE PUR run. Release builds usually read 0 by chance. Fix: initialise both CE fields to CE0 in the
constructor.

### 3.17 HARQ code-bit lookup read past the LTE MCS table
`LteSpectrumPhy::EndRxData` stores the code bits of a NACKed TB as `size / EffectiveCodingRate[mcs]`.
That table has the 29 LTE MCS entries, but NB-IoT grants carry NB MCS/ITBS values that can fall
outside it. ASan reports a global-buffer-overflow on the UL NACK path (20 UEs, data BLER 0.5).
The stored value is not used by the NB BLER model, which only counts HARQ attempts. Fix: clamp the
index to 28 on the UL and DL paths. This changes no output: with the same arguments, the fixed ASan
binary and the unfixed release binary give identical Energy, EnergyByState, RA, DataRecep and KPI
files (only wall time differs).

### 3.18 EDT at a cell without the UE context hung the simulator
Neighbour-cell EDT (`forceResumeNeighbor=1`, EDT): the eNB forwarded the control-plane EDT SDU to
`EpcEnbApplication`. That application looked up a resume context that only the other eNB holds, and
dereferenced `m_resumeRbidTeidMap.end()`, which is undefined behaviour; here the run hung (400 s time-out).
Fix: an eNB without the UE's context answers EDT with the fallback of TS 36.331 5.3.3.4,
RRCConnectionSetup. That needs four pieces:
* `UeManager::RecvRrcEarlyDataRequestNb` checks for the context and falls back; it also takes the
  IMSI from the S-TMSI.
* A new CMAC call, `SetExpectedMsg5Nb`, makes the MAC grant Msg5 after the Msg4 ACK, because an EDT
  Msg3 carries no data-volume report.
* The UE accepts RRCConnectionSetup in `IDLE_EARLY_DATA_TRANSMISSION` and rebinds its bearers to the
  new C-RNTI.
* The UE keeps user data out of that Msg5 (the eNB has no DRB yet), as for an ordinary Msg5.

Result: PDR 1. The failure class is `neighbour_setup`, or `neighbour_retrieve` when retrieval is
enabled: the class follows the flag, but EDT always takes the setup fallback (context retrieval for
EDT is not modelled).

### 3.19 DL NAS data in RRCEarlyDataComplete was delivered in the eNB's event context
The ideal RRC protocol schedules every message with `Simulator::Schedule`, so the UE RRC runs in the
sender's context. Only RRCEarlyDataComplete carries a packet up the UE stack (the echo reply when it
arrives before the EDT completes: SGi delay 1 ms, or an ACK air delay of 40/80 ms). It reached
`Node::ReceiveFromDevice` with the wrong context, and the run hit that function's context assert. Fix: the UE
RRC remembers its node context (from its UL data path) and delivers that packet with
`ScheduleWithContext`.

### 3.20 A DL STATUS PDU that did not fit the TB was fatal
`LteEnbMac` stopped the run (`Insufficient Tx Opportunity for sending a status message`) when an
earlier logical channel had used the TB and the 4-byte RLC STATUS PDU no longer fitted. It hit CE2 with
large SDUs and error floors (21 runs), more often after 3.14 made 7-byte grants usable. Fix: the
STATUS PDU stays pending and the remaining-buffer request asks for another grant.

### 3.21 EDT/PUR NAS packets were tagged in place
The eNB added the `EpsBearerTag` to the packet object that the ideal RRC SAP hands over, which is the
UE's own buffered SDU. If PUR or EDT then fell back (for example the PUR ACK arriving after the
response window) and the UE resent that SDU over the DRB, the eNB added the tag a second time:
`cannot add the same kind of tag twice`. Fix: tag and forward a copy (EDT, PUR and resume paths).

### 3.22 PUR was used in a cell that had not configured it
After a forced neighbour camp the UE kept the PUR configuration of its old cell and sent PUR to an
eNB without its context: `UE manager for ResumeId2 not found`. Fix: a PUR configuration is valid only
in the cell that provided it (TS 36.331 5.3.3.19). Elsewhere the UE takes the resume path.

### 3.23 Cosmetic: UE RRC state names were shifted
The state-name table lacked `CONNECTED_TAU`, so logs printed EDT as an empty name. The table is now
complete.

## 4. Mechanisms checked and found consistent (no change)

* Data BLER floor with little energy effect: a 49 B session has about three data TBs.
* EDT carries the full EDT TBS in Msg3 (no Rel-15 small-TBS option), so at CE1 a 20 B and a 49 B
  EDT cost the same (0.281 J).
* N0 grants use the TBS table of the chosen (ITBS, NRU), PUR the AMC row for its TBS: both come from
  the same AMC tables; small differences (~0.1 s NPUSCH at CE1, 20 B) come from TBS rounding.
* PUR and EDT eligibility apply to the IP packet (app payload + 28 B): PUR up to 97 B app payload.
* The echo reply arrives after the release with RAI on and is not delivered (no MT paging modelled);
  PDR counts UL delivery. With RAI off the reply costs 0.531 vs 0.525 J (2 s delay: 0.627 J).
* Neighbour resume, context retrieve, 5 and 20 UEs in all modes: rc 0, PDR 1, expected failure class.
* Idle timers after the fixes (45 s, 1 ms clock / sparse clock): T3324 0 -> 0.0265 / 0.0291 J;
  3.5 s -> 0.0379 / 0.0404; 30 s -> 0.124 / 0.128; 186 min -> 0.139 / 0.144; eDRX cycle and PTW
  change energy in both clock modes (10.24 s / 0.64 s: 0.238 / 0.277 J).

## 5. Regression runs on the final build

* Clean CE0/1/2 x 4 modes x 49/200 B x 2 seeds: rc 0, PDR 1, no DTX events.
  CE0 49 B: CIoT 0.038 J, EDT 0.030-0.035, PUR 0.025, legacy 0.041. CE1 49 B: 0.32 / 0.28 / 0.32 /
  0.36. CE2 49 B: 0.85 / 0.78 / 0.47 / 1.40. 200 B: 0.60 (CE1) and 2.10 (CE2) in all modes.
* Stress (harsh 0.5/0.25 and knee 0.3/0.15) x 4 modes x 12 seeds: rc 0 everywhere.
  Knee mean E / PDR: CIoT 0.059 / 0.83, EDT 0.113 / 0.83, legacy 0.066 / 0.83, PUR 0.037 / 1.00.
  Harsh: CIoT 0.065 / 0.83, EDT 0.241 / 0.58, legacy 0.304 / 0.75, PUR 0.165 / 0.83.
* Burst 3 / multi 2 / multi 5 x 20 / 200 ms gap x 4 modes x RAI 0/1 x 2 seeds (96 runs): rc 0, PDR 1.
  RAI on: 0.04-0.10 J; RAI off: 0.54-0.58 J (20 s inactivity tail); EDT 0.047 (2 SDUs) to 0.098 J
  (5 SDUs).
* cDRX (RAI off, 20 s inactivity timer): off 1.008 J; 256/10/100 ms 0.222; 2048 ms cycle 0.172;
  80 ms on-duration 0.451; 500 ms inactivity 0.238.
* Neighbour resume / context retrieve / 5 and 20 UEs in all modes: rc 0, PDR 1.
* AddressSanitizer build, multi-UE cases: see section 6.

## 6. AddressSanitizer

Separate copy of the tree configured with `--enable-asan --disable-werror` (no other flags), all
`src/lte` changes synced, `ASAN_OPTIONS=detect_leaks=0`. Nine multi-UE cases, 45 s unless noted:

| Case | Arguments | rc | ASan errors |
|---|---|---|---|
| c1 | CIoT, 20 UEs | 0 | 0 |
| c2 | EDT, 20 UEs | 0 | 0 |
| c3 | PUR, 20 UEs | 0 | 0 (before 3.16: `stoi` out_of_range at exit) |
| c4 | legacy, 20 UEs | 0 | 0 |
| c5 | CIoT, 100 UEs | 0 | 0 |
| c6 | PUR, 100 UEs, RAI + AS RAI | 0 | 0 |
| c7 | CIoT, 20 UEs, data BLER 0.5, ctrl 0.25, RAI + AS RAI | 0 | 0 (before 3.17: 1, global-buffer-overflow) |
| c8 | CIoT, 20 UEs, sparse clock, 120 s, RAI off, cDRX | 0 | 0 |
| c9 | 2 eNBs, neighbour resume + context retrieve, 10 UEs | 0 | 0 |

Rerun on the final build (with 3.17-3.23): all nine cases rc 0, no ASan report. The regression set of
section 5 gives identical numbers on the final build.
