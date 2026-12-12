/* -*-  Mode: C++; c-file-style: "gnu"; indent-tabs-mode:nil; -*- */
/*
 * Copyright (c) 2011, 2012 Centre Tecnologic de Telecomunicacions de Catalunya (CTTC)
 * Copyright (c) 2018 Fraunhofer ESK : RLF extensions
 * Copyright (c) 2022 Communication Networks Institute at TU Dortmund University
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation;
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 *
 * Author: Nicola Baldo <nbaldo@cttc.es>
 *         Budiarto Herman <budiarto.herman@magister.fi>
 * Modified by:
 *          Danilo Abrignani <danilo.abrignani@unibo.it> (Carrier Aggregation - GSoC 2015)
 *          Biljana Bojovic <biljana.bojovic@cttc.es> (Carrier Aggregation)
 *          Vignesh Babu <ns3-dev@esk.fraunhofer.de> (RLF extensions)
 * 			Tim Gebauer <tim.gebauer@tu-dortmund.de> (NB-IoT extensions)
 */

#include "lte-ue-rrc.h"
#include "nb-iot-amc.h"
#include "nb-iot-rai-tag.h"
#include "lte-enb-phy.h"

#include <ns3/fatal-error.h>
#include <ns3/log.h>
#include <ns3/object-map.h>
#include <ns3/object-factory.h>
#include <ns3/simulator.h>

#include <ns3/lte-rlc.h>
#include <ns3/lte-rlc-tm.h>
#include <ns3/lte-rlc-um.h>
#include <ns3/lte-rlc-am.h>
#include <ns3/lte-pdcp.h>
#include <ns3/lte-radio-bearer-info.h>
#include <fstream>
#include <cmath>
#include <limits>
#include <ns3/build-profile.h>
#include <iomanip> 

namespace ns3 {

NS_LOG_COMPONENT_DEFINE ("LteUeRrc");

namespace {

// Rel-13 NB-IoT max UL TBS is 1000 bits (see 36.213 UL TBS tables used by NbIotAmc).
constexpr uint32_t kNbIotUlMaxTbsBytes = 1000 / 8;
// Measured RrcConnectionResumeCompleteNbHeader / SetupCompleteHeader = 2 B ASN.1;
// add ~6 B for typical SRB1 PDCP + RLC AM headers → MSG5 MAC without NAS.
constexpr uint32_t kMsg5CompleteMacBytes = 2 + 6;

} // namespace

/////////////////////////////
// CMAC SAP forwarder
/////////////////////////////

/// UeMemberLteUeCmacSapUser class
class UeMemberLteUeCmacSapUser : public LteUeCmacSapUser
{
public:
  /**
   * Constructor
   *
   * \param rrc the RRC class
   */
  UeMemberLteUeCmacSapUser (LteUeRrc* rrc);

  virtual void SetTemporaryCellRnti (uint16_t rnti);
  virtual void NotifyRandomAccessSuccessful (bool edt);
  virtual void NotifyRandomAccessFailed ();
  virtual void NotifyEnergyState(NbiotEnergyModel::PowerState state);
  virtual bool GetEdtEnabled();
  virtual NbiotEnergyModel::PowerState GetEnergyState();
  virtual void NotifyPurTransmissionFailed ();

private:
  LteUeRrc* m_rrc; ///< the RRC class
};

UeMemberLteUeCmacSapUser::UeMemberLteUeCmacSapUser (LteUeRrc* rrc)
  : m_rrc (rrc)
{
}

void
UeMemberLteUeCmacSapUser::SetTemporaryCellRnti (uint16_t rnti)
{
  m_rrc->DoSetTemporaryCellRnti (rnti);
}


void
UeMemberLteUeCmacSapUser::NotifyRandomAccessSuccessful (bool edt)
{
  m_rrc->DoNotifyRandomAccessSuccessful (edt);
}

void
UeMemberLteUeCmacSapUser::NotifyRandomAccessFailed ()
{
  m_rrc->DoNotifyRandomAccessFailed ();
}

void
UeMemberLteUeCmacSapUser::NotifyEnergyState(NbiotEnergyModel::PowerState state)
{
  m_rrc->DoNotifyEnergyState(state);
}

NbiotEnergyModel::PowerState
UeMemberLteUeCmacSapUser::GetEnergyState()
{
  return m_rrc->DoGetEnergyState();
}

bool
UeMemberLteUeCmacSapUser::GetEdtEnabled()
{
  return m_rrc->DoGetEdtEnabled();
}

void
UeMemberLteUeCmacSapUser::NotifyPurTransmissionFailed ()
{
  m_rrc->DoNotifyPurTransmissionFailed ();
}




/// Map each of UE RRC states to its string representation.
static const std::string g_ueRrcStateName[LteUeRrc::NUM_STATES] =
{
  "IDLE_START",
  "IDLE_CELL_SEARCH",
  "IDLE_WAIT_MIB_SIB1",
  "IDLE_WAIT_MIB",
  "IDLE_WAIT_SIB1",
  "IDLE_CAMPED_NORMALLY",
  "IDLE_WAIT_SIB2",
  "IDLE_RANDOM_ACCESS",
  "IDLE_CONNECTING",
  "CONNECTED_NORMALLY",
  "CONNECTED_HANDOVER",
  "CONNECTED_PHY_PROBLEM",
  "CONNECTED_REESTABLISHING",
  "IDLE_SUSPEND_EDRX",
  "IDLE_SUSPEND_PSM",
  "CONNECTED_TAU",
  "IDLE_EARLY_DATA_TRANSMISSION"
};

/**
 * \param s The UE RRC state.
 * \return The string representation of the given state.
 */
static const std::string & ToString (LteUeRrc::State s)
{
  return g_ueRrcStateName[s];
}


/////////////////////////////
// ue RRC methods
/////////////////////////////

NS_OBJECT_ENSURE_REGISTERED (LteUeRrc);


LteUeRrc::LteUeRrc ()
  : m_cmacSapProvider (0),
    m_rrcSapUser (0),
    m_macSapProvider (0),
    m_asSapUser (0),
    m_ccmRrcSapProvider (0),
    m_state (IDLE_START),
    m_imsi (0),
    m_rnti (0),
    m_cellId (0),
    m_useRlcSm (true),
    m_connectionPending (false),
    m_hasReceivedMib (false),
    m_hasReceivedSib1 (false),
    m_hasReceivedSib2 (false),
    m_csgWhiteList (0),
    m_noOfSyncIndications (0),
    m_leaveConnectedMode (false),
    m_previousCellId (0),
    m_connEstFailCountLimit (0),
    m_connEstFailCount (0),
    m_t3412(Days(5)),
    m_t3324(MilliSeconds(3500)),
    m_tauDuration(MilliSeconds(100)),
    m_mibAcquireDuration(MilliSeconds(80)),
    m_tauCount(0),
    m_mibAcquireCount(0),
    m_useEdtPreamble(false),
    m_enablePur(false),
    m_enableRai(false),
    m_purInProgress(false),
    m_purConfigTime(Seconds (0)),
    m_purConsecutiveSkips(0),
    m_purRefRsrp(std::numeric_limits<double>::quiet_NaN ()),
    m_sparsePhyClock(false),
    m_ueHoldsSparseDemand(false),
    m_enableCdrx(false),
    m_cdrxActive(false),
    m_cdrxCycle(MilliSeconds(256)),
    m_cdrxOnDuration(MilliSeconds(10)),
    m_cdrxInactivityTimer(MilliSeconds(100)),
    m_cdrxOnCount(0),
    m_numberOfComponentCarriers (MIN_NO_CC),
    m_energyModel(NbiotEnergyModel(BG96(),0))
{
  NS_LOG_FUNCTION (this);
  m_cphySapUser.push_back (new MemberLteUeCphySapUser<LteUeRrc> (this));
  m_cmacSapUser.push_back (new UeMemberLteUeCmacSapUser (this));
  m_cphySapProvider.push_back(0);
  m_cmacSapProvider.push_back(0);
  m_rrcSapProvider = new MemberLteUeRrcSapProvider<LteUeRrc> (this);
  m_drbPdcpSapUser = new LtePdcpSpecificLtePdcpSapUser<LteUeRrc> (this);
  m_asSapProvider = new MemberLteAsSapProvider<LteUeRrc> (this);
  m_ccmRrcSapUser = new MemberLteUeCcmRrcSapUser<LteUeRrc> (this);
}

LteUeRrc::~LteUeRrc ()
{
  NS_LOG_FUNCTION (this);
}

void
LteUeRrc::DoDispose ()
{
  NS_LOG_FUNCTION (this);
  if (m_tauTimeout.IsPending ())
    {
      m_tauTimeout.Cancel ();
    }
  if (m_mibAcquireTimeout.IsPending ())
    {
      m_mibAcquireTimeout.Cancel ();
    }
  StopCdrxCycle ();
  if (m_purResponseWindow.IsPending ())
    {
      m_purResponseWindow.Cancel ();
    }
  if (m_purOccasionEvent.IsPending ())
    {
      m_purOccasionEvent.Cancel ();
    }
  if (m_purResponseListenEvent.IsPending ())
    {
      m_purResponseListenEvent.Cancel ();
    }
  if(m_logging){
    LogEnergyRemaining();
  }
  for ( uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
   {
      delete m_cphySapUser.at(i);
      delete m_cmacSapUser.at(i);
   }
  m_cphySapUser.clear ();
  m_cmacSapUser.clear ();
  delete m_rrcSapProvider;
  delete m_drbPdcpSapUser;
  delete m_asSapProvider;
  delete m_ccmRrcSapUser;
  m_cphySapProvider.erase(m_cphySapProvider.begin(), m_cphySapProvider.end());
  m_cphySapProvider.clear();
  m_cmacSapProvider.erase(m_cmacSapProvider.begin(), m_cmacSapProvider.end());
  m_cmacSapProvider.clear();
  m_drbMap.clear ();
}

TypeId
LteUeRrc::GetTypeId (void)
{
  static TypeId tid = TypeId ("ns3::LteUeRrc")
    .SetParent<Object> ()
    .SetGroupName ("Lte")
    .AddConstructor<LteUeRrc> ()
    .AddAttribute ("DataRadioBearerMap", "List of UE RadioBearerInfo for Data Radio Bearers by LCID.",
                   ObjectMapValue (),
                   MakeObjectMapAccessor (&LteUeRrc::m_drbMap),
                   MakeObjectMapChecker<LteDataRadioBearerInfo> ())
    .AddAttribute ("Srb0", "SignalingRadioBearerInfo for SRB0",
                   PointerValue (),
                   MakePointerAccessor (&LteUeRrc::m_srb0),
                   MakePointerChecker<LteSignalingRadioBearerInfo> ())
    .AddAttribute ("Srb1", "SignalingRadioBearerInfo for SRB1",
                   PointerValue (),
                   MakePointerAccessor (&LteUeRrc::m_srb1),
                   MakePointerChecker<LteSignalingRadioBearerInfo> ())
    .AddAttribute ("CellId",
                   "Serving cell identifier",
                   UintegerValue (0), // unused, read-only attribute
                   MakeUintegerAccessor (&LteUeRrc::GetCellId),
                   MakeUintegerChecker<uint16_t> ())
    .AddAttribute ("C-RNTI",
                   "Cell Radio Network Temporary Identifier",
                   UintegerValue (0), // unused, read-only attribute
                   MakeUintegerAccessor (&LteUeRrc::GetRnti),
                   MakeUintegerChecker<uint16_t> ())
    .AddAttribute ("T300",
                   "Timer for the RRC Connection Establishment procedure "
                   "(i.e., the procedure is deemed as failed if it takes longer than this). "
                   "Standard values: 100ms, 200ms, 300ms, 400ms, 600ms, 1000ms, 1500ms, 2000ms",
                   TimeValue (MilliSeconds (30000)), //see 3GPP 36.331 UE-TimersAndConstants & RLF-TimersAndConstants
                   MakeTimeAccessor (&LteUeRrc::m_t300),
                   MakeTimeChecker (MilliSeconds (2500), MilliSeconds (60000)))
    .AddAttribute ("T310",
                   "Timer for detecting the Radio link failure "
                   "(i.e., the radio link is deemed as failed if this timer expires). "
                   "Standard values: 0ms 50ms, 100ms, 200ms, 500ms, 1000ms, 2000ms",
                   TimeValue (MilliSeconds (1000)), //see 3GPP 36.331 UE-TimersAndConstants & RLF-TimersAndConstants
                   MakeTimeAccessor (&LteUeRrc::m_t310),
                   MakeTimeChecker (MilliSeconds (0), MilliSeconds (2000)))
    .AddAttribute ("N310",
                   "This specifies the maximum number of out-of-sync indications. "
                   "Standard values: 1, 2, 3, 4, 6, 8, 10, 20",
                   UintegerValue (6), //see 3GPP 36.331 UE-TimersAndConstants & RLF-TimersAndConstants
                   MakeUintegerAccessor (&LteUeRrc::m_n310),
                   MakeUintegerChecker<uint8_t> (1, 20))
    .AddAttribute ("N311",
                   "This specifies the maximum number of in-sync indications. "
                   "Standard values: 1, 2, 3, 4, 5, 6, 8, 10",
                   UintegerValue (2), //see 3GPP 36.331 UE-TimersAndConstants & RLF-TimersAndConstants
                   MakeUintegerAccessor (&LteUeRrc::m_n311),
                   MakeUintegerChecker<uint8_t> (1, 10))
    .AddAttribute ("eDRX", 
                   "This specifies the maximum number of in-sync indications. "
                   "Standard values: 1, 2, 3, 4, 5, 6, 8, 10",
                   BooleanValue(true), //see 3GPP 36.331 UE-TimersAndConstants & RLF-TimersAndConstants
                   MakeBooleanAccessor(&LteUeRrc::m_enableEDRX),
                   MakeBooleanChecker()) // PASCAL: Beschreibung der Attribute falsch
    .AddAttribute ("PSM",
                   "This specifies the maximum number of in-sync indications. "
                   "Standard values: 1, 2, 3, 4, 5, 6, 8, 10",
                   BooleanValue(true), //see 3GPP 36.331 UE-TimersAndConstants & RLF-TimersAndConstants
                   MakeBooleanAccessor(&LteUeRrc::m_enablePSM),
                   MakeBooleanChecker())
    .AddAttribute ("CIoT-Opt",
                   "This specifies the maximum number of in-sync indications. "
                   "Standard values: 1, 2, 3, 4, 5, 6, 8, 10",
                   BooleanValue(false), //see 3GPP 36.331 UE-TimersAndConstants & RLF-TimersAndConstants
                   MakeBooleanAccessor(&LteUeRrc::m_cIotOpt),
                   MakeBooleanChecker())
    .AddAttribute ("EDT",
                   "This specifies the maximum number of in-sync indications. "
                   "Standard values: 1, 2, 3, 4, 5, 6, 8, 10",
                   BooleanValue(false), //see 3GPP 36.331 UE-TimersAndConstants & RLF-TimersAndConstants
                   MakeBooleanAccessor(&LteUeRrc::m_edt),
                   MakeBooleanChecker())
    .AddAttribute ("EnablePur",
                   "If true, use PUR for UL from RRC suspend (TS 36.331 §5.3.3.1c).",
                   BooleanValue (false),
                   MakeBooleanAccessor (&LteUeRrc::m_enablePur),
                   MakeBooleanChecker ())
    .AddAttribute ("LogEnergyTimeline",
                   "Write every energy-state transition to EnergyTimeline.csv (analysis only).",
                   BooleanValue (false),
                   MakeBooleanAccessor (&LteUeRrc::m_logEnergyTimeline),
                   MakeBooleanChecker ())
    .AddAttribute ("EnableRai",
                   "If true, set RAI on resume-complete / PUR UL.",
                   BooleanValue (false),
                   MakeBooleanAccessor (&LteUeRrc::m_enableRai),
                   MakeBooleanChecker ())
    .AddAttribute ("T3324",
                   "NAS timer T3324: active-time before PSM (TS 24.008/24.301). "
                   "3GPP max reachable window ≈ 186 min.",
                   TimeValue (MilliSeconds (3500)),
                   MakeTimeAccessor (&LteUeRrc::m_t3324),
                   MakeTimeChecker (Seconds (0), Minutes (186)))
    .AddAttribute ("T3412",
                   "NAS timer T3412: periodic TAU / PSM cycle (TS 24.301 extended). "
                   "0 deactivates; max ≈ 413 days (Rel-13).",
                   TimeValue (Days (5)),
                   MakeTimeAccessor (&LteUeRrc::m_t3412),
                   MakeTimeChecker (Seconds (0), Days (413)))
    .AddAttribute ("TauDuration",
                   "P2.2 stub: active-time billed for a periodic TAU wake "
                   "(idle rail; no full NAS message exchange yet).",
                   TimeValue (MilliSeconds (100)),
                   MakeTimeAccessor (&LteUeRrc::m_tauDuration),
                   MakeTimeChecker (MilliSeconds (1), Minutes (60)))
    .AddAttribute ("MibAcquireDuration",
                   "P2.3: DL listen billed when reacquiring MIB-NB after PSM "
                   "(TR 45.820 / TS 36.331). NPBCH period scale.",
                   TimeValue (MilliSeconds (80)),
                   MakeTimeAccessor (&LteUeRrc::m_mibAcquireDuration),
                   MakeTimeChecker (MilliSeconds (10), MilliSeconds (640)))
    .AddAttribute ("EnableCdrx",
                   "P2.5: enable connected-mode DRX energy duty-cycle "
                   "(TS 36.321 §5.7 / 36.331 DRX-Config-NB). Default off.",
                   BooleanValue (false),
                   MakeBooleanAccessor (&LteUeRrc::m_enableCdrx),
                   MakeBooleanChecker ())
    .AddAttribute ("CdrxCycle",
                   "NB-IoT long DRX cycle (TS 36.331 drx-Cycle sf256…sf9216).",
                   TimeValue (MilliSeconds (256)),
                   MakeTimeAccessor (&LteUeRrc::m_cdrxCycle),
                   MakeTimeChecker (MilliSeconds (256), MilliSeconds (9216)))
    .AddAttribute ("CdrxOnDuration",
                   "Connected DRX On Duration (NPDCCH listen; pp1…pp32 scale).",
                   TimeValue (MilliSeconds (10)),
                   MakeTimeAccessor (&LteUeRrc::m_cdrxOnDuration),
                   MakeTimeChecker (MilliSeconds (1), MilliSeconds (320)))
    .AddAttribute ("CdrxInactivityTimer",
                   "Connected DRX inactivity before entering DRX cycle "
                   "(TS 36.321 drx-InactivityTimer, Time model).",
                   TimeValue (MilliSeconds (100)),
                   MakeTimeAccessor (&LteUeRrc::m_cdrxInactivityTimer),
                   MakeTimeChecker (MilliSeconds (1), Seconds (10)))
    .AddAttribute ("InitialEnergyJ",
                   "Initial UE battery energy in joules for NbiotEnergyModel.",
                   DoubleValue (18000.0),
                   MakeDoubleAccessor (&LteUeRrc::SetInitialEnergyJ, &LteUeRrc::GetInitialEnergyJ),
                   MakeDoubleChecker<double> (0.0))
    .AddAttribute ("PsmPowerW",
                   "UE power draw in PSM (watts).",
                   DoubleValue (3.8 * 3.9e-6),
                   MakeDoubleAccessor (&LteUeRrc::SetPsmPowerW, &LteUeRrc::GetPsmPowerW),
                   MakeDoubleChecker<double> (0.0))
    .AddAttribute ("IdlePowerW",
                   "UE power draw in RRC connected idle (watts).",
                   DoubleValue (3.8 * 0.81e-3),
                   MakeDoubleAccessor (&LteUeRrc::SetIdlePowerW, &LteUeRrc::GetIdlePowerW),
                   MakeDoubleChecker<double> (0.0))
    .AddAttribute ("EdrxPowerW",
                   "UE power draw in suspended eDRX (watts).",
                   DoubleValue (3.8 * 0.81e-3),
                   MakeDoubleAccessor (&LteUeRrc::SetEdrxPowerW, &LteUeRrc::GetEdrxPowerW),
                   MakeDoubleChecker<double> (0.0))
    .AddAttribute ("DrxPowerW",
                   "UE power draw in suspended DRX (watts).",
                   DoubleValue (3.8 * 1.56e-3),
                   MakeDoubleAccessor (&LteUeRrc::SetDrxPowerW, &LteUeRrc::GetDrxPowerW),
                   MakeDoubleChecker<double> (0.0))
    .AddAttribute ("UplinkPowerW",
                   "UE power draw while transmitting NPRACH/NPUSCH (watts).",
                   DoubleValue (3.8 * 155e-3),
                   MakeDoubleAccessor (&LteUeRrc::SetUplinkPowerW, &LteUeRrc::GetUplinkPowerW),
                   MakeDoubleChecker<double> (0.0))
    .AddAttribute ("DownlinkPowerW",
                   "UE power draw while receiving NPDCCH/NPDSCH (watts).",
                   DoubleValue (80e-3),
                   MakeDoubleAccessor (&LteUeRrc::SetDownlinkPowerW, &LteUeRrc::GetDownlinkPowerW),
                   MakeDoubleChecker<double> (0.0))
    .AddTraceSource ("MibReceived",
                     "trace fired upon reception of Master Information Block",
                     MakeTraceSourceAccessor (&LteUeRrc::m_mibReceivedTrace),
                     "ns3::LteUeRrc::MibSibHandoverTracedCallback")
    .AddTraceSource ("Sib1Received",
                     "trace fired upon reception of System Information Block Type 1",
                     MakeTraceSourceAccessor (&LteUeRrc::m_sib1ReceivedTrace),
                     "ns3::LteUeRrc::MibSibHandoverTracedCallback")
    .AddTraceSource ("Sib2Received",
                     "trace fired upon reception of System Information Block Type 2",
                     MakeTraceSourceAccessor (&LteUeRrc::m_sib2ReceivedTrace),
                     "ns3::LteUeRrc::ImsiCidRntiTracedCallback")
    .AddTraceSource ("StateTransition",
                     "trace fired upon every UE RRC state transition",
                     MakeTraceSourceAccessor (&LteUeRrc::m_stateTransitionTrace),
                     "ns3::LteUeRrc::StateTracedCallback")
    .AddTraceSource ("InitialCellSelectionEndOk",
                     "trace fired upon successful initial cell selection procedure",
                     MakeTraceSourceAccessor (&LteUeRrc::m_initialCellSelectionEndOkTrace),
                     "ns3::LteUeRrc::CellSelectionTracedCallback")
    .AddTraceSource ("InitialCellSelectionEndError",
                     "trace fired upon failed initial cell selection procedure",
                     MakeTraceSourceAccessor (&LteUeRrc::m_initialCellSelectionEndErrorTrace),
                     "ns3::LteUeRrc::CellSelectionTracedCallback")
    .AddTraceSource ("RandomAccessSuccessful",
                     "trace fired upon successful completion of the random access procedure",
                     MakeTraceSourceAccessor (&LteUeRrc::m_randomAccessSuccessfulTrace),
                     "ns3::LteUeRrc::ImsiCidRntiTracedCallback")
    .AddTraceSource ("RandomAccessError",
                     "trace fired upon failure of the random access procedure",
                     MakeTraceSourceAccessor (&LteUeRrc::m_randomAccessErrorTrace),
                     "ns3::LteUeRrc::ImsiCidRntiTracedCallback")
    .AddTraceSource ("ConnectionEstablished",
                     "trace fired upon successful RRC connection establishment",
                     MakeTraceSourceAccessor (&LteUeRrc::m_connectionEstablishedTrace),
                     "ns3::LteUeRrc::ImsiCidRntiTracedCallback")
    .AddTraceSource ("ConnectionTimeout",
                     "trace fired upon timeout RRC connection establishment because of T300",
                     MakeTraceSourceAccessor (&LteUeRrc::m_connectionTimeoutTrace),
                     "ns3::LteUeRrc::ImsiCidRntiCountTracedCallback")
    .AddTraceSource ("ConnectionReconfiguration",
                     "trace fired upon RRC connection reconfiguration",
                     MakeTraceSourceAccessor (&LteUeRrc::m_connectionReconfigurationTrace),
                     "ns3::LteUeRrc::ImsiCidRntiTracedCallback")
    .AddTraceSource ("HandoverStart",
                     "trace fired upon start of a handover procedure",
                     MakeTraceSourceAccessor (&LteUeRrc::m_handoverStartTrace),
                     "ns3::LteUeRrc::MibSibHandoverTracedCallback")
    .AddTraceSource ("HandoverEndOk",
                     "trace fired upon successful termination of a handover procedure",
                     MakeTraceSourceAccessor (&LteUeRrc::m_handoverEndOkTrace),
                     "ns3::LteUeRrc::ImsiCidRntiTracedCallback")
    .AddTraceSource ("HandoverEndError",
                     "trace fired upon failure of a handover procedure",
                     MakeTraceSourceAccessor (&LteUeRrc::m_handoverEndErrorTrace),
                     "ns3::LteUeRrc::ImsiCidRntiTracedCallback")
    .AddTraceSource ("SCarrierConfigured",
                     "trace fired after configuring secondary carriers",
                     MakeTraceSourceAccessor (&LteUeRrc::m_sCarrierConfiguredTrace),
                     "ns3::LteUeRrc::SCarrierConfiguredTracedCallback")
    .AddTraceSource ("Srb1Created",
                     "trace fired after SRB1 is created",
                     MakeTraceSourceAccessor (&LteUeRrc::m_srb1CreatedTrace),
                     "ns3::LteUeRrc::ImsiCidRntiTracedCallback")
    .AddTraceSource ("DrbCreated",
                     "trace fired after DRB is created",
                     MakeTraceSourceAccessor (&LteUeRrc::m_drbCreatedTrace),
                     "ns3::LteUeRrc::ImsiCidRntiLcIdTracedCallback")
   .AddTraceSource ("RadioLinkFailure",
                    "trace fired upon failure of radio link",
                    MakeTraceSourceAccessor (&LteUeRrc::m_radioLinkFailureTrace),
                    "ns3::LteUeRrc::ImsiCidRntiTracedCallback")
   .AddTraceSource ("PhySyncDetection",
                    "trace fired upon receiving in Sync or out of Sync indications from UE PHY",
                    MakeTraceSourceAccessor (&LteUeRrc::m_phySyncDetectionTrace),
                    "ns3::LteUeRrc::PhySyncDetectionTracedCallback")
  ;
  return tid;
}


void
LteUeRrc::SetLteUeCphySapProvider (LteUeCphySapProvider * s)
{
  NS_LOG_FUNCTION (this << s);
  m_cphySapProvider.at(0) = s;
}

void
LteUeRrc::SetLteUeCphySapProvider (LteUeCphySapProvider * s, uint8_t index)
{
  NS_LOG_FUNCTION (this << s);
  m_cphySapProvider.at(index) = s;
}

LteUeCphySapUser*
LteUeRrc::GetLteUeCphySapUser ()
{
  NS_LOG_FUNCTION (this);
  return m_cphySapUser.at(0);
}

LteUeCphySapUser*
LteUeRrc::GetLteUeCphySapUser (uint8_t index)
{
  NS_LOG_FUNCTION (this);
  return m_cphySapUser.at(index);
}

void
LteUeRrc::SetLteUeCmacSapProvider (LteUeCmacSapProvider * s)
{
  NS_LOG_FUNCTION (this << s);
  m_cmacSapProvider.at (0) = s;
}

void
LteUeRrc::SetLteUeCmacSapProvider (LteUeCmacSapProvider * s, uint8_t index)
{
  NS_LOG_FUNCTION (this << s);
  m_cmacSapProvider.at (index) = s;
}

LteUeCmacSapUser*
LteUeRrc::GetLteUeCmacSapUser ()
{
  NS_LOG_FUNCTION (this);
  return m_cmacSapUser.at (0);
}

LteUeCmacSapUser*
LteUeRrc::GetLteUeCmacSapUser (uint8_t index)
{
  NS_LOG_FUNCTION (this);
  return m_cmacSapUser.at (index);
}

void
LteUeRrc::SetLteUeRrcSapUser (LteUeRrcSapUser * s)
{
  NS_LOG_FUNCTION (this << s);
  m_rrcSapUser = s;
}

LteUeRrcSapProvider*
LteUeRrc::GetLteUeRrcSapProvider ()
{
  NS_LOG_FUNCTION (this);
  return m_rrcSapProvider;
}

void
LteUeRrc::SetLteMacSapProvider (LteMacSapProvider * s)
{
  NS_LOG_FUNCTION (this << s);
  m_macSapProvider = s;
}

void
LteUeRrc::SetLteCcmRrcSapProvider (LteUeCcmRrcSapProvider * s)
{
  NS_LOG_FUNCTION (this << s);
  m_ccmRrcSapProvider = s;
}

LteUeCcmRrcSapUser*
LteUeRrc::GetLteCcmRrcSapUser ()
{
  NS_LOG_FUNCTION (this);
  return m_ccmRrcSapUser;
}

void
LteUeRrc::SetAsSapUser (LteAsSapUser* s)
{
  m_asSapUser = s;
}

LteAsSapProvider* 
LteUeRrc::GetAsSapProvider ()
{
  return m_asSapProvider;
}

void 
LteUeRrc::SetImsi (uint64_t imsi)
{
  NS_LOG_FUNCTION (this << imsi);
  m_imsi = imsi;
  m_energyModel.SetImsi(m_imsi);

  //Communicate the IMSI to MACs and PHYs for all the component carriers
  for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
    {
      m_cmacSapProvider.at(i)->SetImsi (m_imsi);
      m_cphySapProvider.at(i)->SetImsi (m_imsi);
    }
}

void
LteUeRrc::StorePreviousCellId (uint16_t cellId)
{
  NS_LOG_FUNCTION (this << cellId);
  m_previousCellId = cellId;
}

uint64_t
LteUeRrc::GetImsi (void) const
{
  return m_imsi;
}

uint16_t
LteUeRrc::GetRnti () const
{
  NS_LOG_FUNCTION (this);
  return m_rnti;
}

uint16_t
LteUeRrc::GetCellId () const
{
  NS_LOG_FUNCTION (this);
  return m_cellId;
}


uint8_t 
LteUeRrc::GetUlBandwidth () const
{
  NS_LOG_FUNCTION (this);
  return m_ulBandwidth;
}

uint8_t 
LteUeRrc::GetDlBandwidth () const
{
  NS_LOG_FUNCTION (this);
  return m_dlBandwidth;
}

uint32_t
LteUeRrc::GetDlEarfcn () const
{
  return m_dlEarfcn;
}

uint32_t 
LteUeRrc::GetUlEarfcn () const
{
  NS_LOG_FUNCTION (this);
  return m_ulEarfcn;
}

LteUeRrc::State
LteUeRrc::GetState (void) const
{
  NS_LOG_FUNCTION (this);
  return m_state;
}

uint16_t
LteUeRrc::GetPreviousCellId () const
{
  NS_LOG_FUNCTION (this);
  return m_previousCellId;
}

void
LteUeRrc::SetUseRlcSm (bool val) 
{
  NS_LOG_FUNCTION (this);
  m_useRlcSm = val;
}


void
LteUeRrc::DoInitialize (void)
{
  NS_LOG_FUNCTION (this);

  // setup the UE side of SRB0
  uint8_t lcid = 0;
  m_resumeId = 0;
  Ptr<LteRlc> rlc = CreateObject<LteRlcTm> ()->GetObject<LteRlc> ();
  rlc->SetLteMacSapProvider (m_macSapProvider);
  rlc->SetRnti (m_rnti);
  rlc->SetLcId (lcid);

  m_srb0 = CreateObject<LteSignalingRadioBearerInfo> ();
  m_srb0->m_rlc = rlc;
  m_srb0->m_srbIdentity = 0;
  LteUeRrcSapUser::SetupParameters ueParams;
  ueParams.srb0SapProvider = m_srb0->m_rlc->GetLteRlcSapProvider ();
  ueParams.srb1SapProvider = 0;
  m_rrcSapUser->Setup (ueParams);

  // CCCH (LCID 0) is pre-configured, here is the hardcoded configuration:
  LteUeCmacSapProvider::LogicalChannelConfig lcConfig;
  lcConfig.priority = 0; // highest priority
  lcConfig.prioritizedBitRateKbps = 65535; // maximum
  lcConfig.bucketSizeDurationMs = 65535; // maximum
  lcConfig.logicalChannelGroup = 0; // all SRBs mapped to LCG 0
  LteMacSapUser* msu = m_ccmRrcSapProvider->ConfigureSignalBearer(lcid, lcConfig, rlc->GetLteMacSapUser ());
  m_cmacSapProvider.at (0)->AddLc (lcid, lcConfig, msu);
}

void
LteUeRrc::InitializeSap (void)
{
  if (m_numberOfComponentCarriers < MIN_NO_CC || m_numberOfComponentCarriers > MAX_NO_CC)
    {
      // this check is needed in order to maintain backward compatibility with scripts and tests
      // if case lte-helper is not used (like in several tests) the m_numberOfComponentCarriers
      // is not set and then an error is raised
      // In this case m_numberOfComponentCarriers is set to 1
      m_numberOfComponentCarriers = MIN_NO_CC;
    }
  if (m_numberOfComponentCarriers > MIN_NO_CC )
    {
      for ( uint16_t i = 1; i < m_numberOfComponentCarriers; i++)
        {
          m_cphySapUser.push_back(new MemberLteUeCphySapUser<LteUeRrc> (this));
          m_cmacSapUser.push_back(new UeMemberLteUeCmacSapUser (this));
          m_cphySapProvider.push_back(0);
          m_cmacSapProvider.push_back(0);
        }
    }
}
void LteUeRrc::LogRA(bool success, Time timetillconnection){
        std::string logfile_path = m_logdir+"RA.log";
        std::ofstream logfile;
        logfile.open(logfile_path, std::ios_base::app);
        if(success){
          logfile << m_imsi << "," << uint(m_cmacSapProvider.at(0)->GetCoverageEnhancementLevel())
                  << "," << timetillconnection.GetMilliSeconds () << "," << m_cellId << "\n";
        }else{
          logfile << m_imsi << "," << -1 << "," << m_cellId << "\n";
        } 
        logfile.close();
}

void LteUeRrc::LogDataTransmission(){
        std::string logfile_path = m_logdir+"DataTrans.log";
        std::ofstream logfile;
        logfile.open(logfile_path, std::ios_base::app);
        logfile <<  m_imsi << "," << Simulator::Now().GetMilliSeconds() << "," << m_cellId << "\n";
        logfile.close();
}

void LteUeRrc::LogEnergyRemaining(){
        // Legacy one-line remaining-energy snapshot (imsi,ce,J_remaining,fraction,cellId)
        std::string logfile_path = m_logdir+"Energy.log";
        std::ofstream logfile;
        logfile.open(logfile_path, std::ios_base::app);
        logfile <<  m_imsi << "," << uint(m_cmacSapProvider.at(0)->GetCoverageEnhancementLevel())<< "," << std::setprecision(15) << m_energyModel.GetEnergyRemaining() << "," << m_energyModel.GetEnergyRemainingFraction() << "," << m_cellId <<"\n";
        logfile.close();

        // P1.2 structured per-state summary (see docs/nbiot/notes/energy-csv-schema.md)
        // Columns: imsi,ce,cellId,state,dwell_s,energy_J,energy_remaining_J,energy_initial_J
        const NbiotEnergyModel::PowerState states[] = {
            NbiotEnergyModel::PowerState::RRC_CONNECTED_IDLE,
            NbiotEnergyModel::PowerState::RRC_CONNECTED_RECEIVING_NPDSCH,
            NbiotEnergyModel::PowerState::RRC_CONNECTED_RECEIVING_NPDCCH,
            NbiotEnergyModel::PowerState::RRC_CONNECTED_SENDING_NPRACH,
            NbiotEnergyModel::PowerState::RRC_CONNECTED_SENDING_NPUSCH,
            NbiotEnergyModel::PowerState::RRC_CONNECTED_SENDING_NPUSCH_F2,
            NbiotEnergyModel::PowerState::RRC_SUSPENDED_DRX,
            NbiotEnergyModel::PowerState::RRC_SUSPENDED_EDRX,
            NbiotEnergyModel::PowerState::RRC_SUSPENDED_PSM,
            NbiotEnergyModel::PowerState::OFF,
        };
        std::string byStatePath = m_logdir + "EnergyByState.csv";
        bool needHeader = true;
        {
          std::ifstream existing(byStatePath);
          needHeader = !existing.good() || existing.peek() == std::ifstream::traits_type::eof();
        }
        std::ofstream byState;
        byState.open(byStatePath, std::ios_base::app);
        if (needHeader)
          {
            byState << "imsi,ce,cellId,state,dwell_s,energy_J,energy_remaining_J,energy_initial_J\n";
          }
        const uint32_t ce = uint(m_cmacSapProvider.at(0)->GetCoverageEnhancementLevel());
        const double remainingJ = m_energyModel.GetEnergyRemaining();
        const double initialJ = m_energyModel.GetEnergyInitial();
        for (NbiotEnergyModel::PowerState st : states)
          {
            const double dwellMs = m_energyModel.GetTimeSpendInStateMs(st);
            const double energyJ = m_energyModel.GetEnergySpendInState(st);
            if (dwellMs <= 0.0 && energyJ <= 0.0)
              {
                continue;
              }
            byState << m_imsi << "," << ce << "," << m_cellId << ","
                    << NbiotEnergyModel::PowerStateToString(st) << ","
                    << std::setprecision(15) << (dwellMs / 1000.0) << ","
                    << energyJ << "," << remainingJ << "," << initialJ << "\n";
          }
        byState.close();
}

void LteUeRrc::SetLogDir(std::string dirname){
  m_logdir = dirname;
  m_rrcSapUser->SetLogDir(dirname);
}

void
LteUeRrc::SetInitialEnergyJ(double joules)
{
  m_energyModel.SetInitialEnergyJ(joules);
}
double
LteUeRrc::GetInitialEnergyJ() const
{
  return m_energyModel.GetEnergyInitial();
}
double
LteUeRrc::GetEnergyRemainingJ()
{
  return m_energyModel.GetEnergyRemaining();
}
void
LteUeRrc::SetPsmPowerW(double watts)
{
  m_energyModel.SetPsmPower(watts);
}
double
LteUeRrc::GetPsmPowerW() const
{
  return m_energyModel.GetPsmPower();
}
void
LteUeRrc::SetIdlePowerW(double watts)
{
  m_energyModel.SetIdlePower(watts);
}
double
LteUeRrc::GetIdlePowerW() const
{
  return m_energyModel.GetIdlePower();
}
void
LteUeRrc::SetEdrxPowerW(double watts)
{
  m_energyModel.SetEdrxPower(watts);
}
double
LteUeRrc::GetEdrxPowerW() const
{
  return m_energyModel.GetEdrxPower();
}
void
LteUeRrc::SetDrxPowerW(double watts)
{
  m_energyModel.SetDrxPower(watts);
}
double
LteUeRrc::GetDrxPowerW() const
{
  return m_energyModel.GetDrxPower();
}
void
LteUeRrc::SetUplinkPowerW(double watts)
{
  m_energyModel.SetUplinkPower(watts);
}
double
LteUeRrc::GetUplinkPowerW() const
{
  return m_energyModel.GetUplinkPower();
}
void
LteUeRrc::SetDownlinkPowerW(double watts)
{
  m_energyModel.SetDownlinkPower(watts);
}
double
LteUeRrc::GetDownlinkPowerW() const
{
  return m_energyModel.GetDownlinkPower();
}

uint32_t
LteUeRrc::GetTauCount () const
{
  return m_tauCount;
}

void
LteUeRrc::StartPsmCycle ()
{
  NS_LOG_FUNCTION (this);
  SwitchToState (IDLE_SUSPEND_PSM);
}

void
LteUeRrc::FinishTauStub ()
{
  NS_LOG_FUNCTION (this << ToString (m_state));
  if (m_state != CONNECTED_TAU)
    {
      return;
    }
  // MO data or upper-layer connect: fall back to existing wake / MIB path.
  if (!m_packetStored.empty () || m_connectionPending)
    {
      DoConnect ();
      return;
    }
  if (m_enablePSM)
    {
      SwitchToState (IDLE_SUSPEND_PSM);
    }
  else if (m_enableEDRX)
    {
      SwitchToState (IDLE_SUSPEND_EDRX);
    }
  else
    {
      // Neither eDRX nor PSM: RRC idle with ordinary paging DRX (PagingCycle).
      SwitchToState (IDLE_SUSPEND_EDRX);
    }
}

uint32_t
LteUeRrc::GetMibAcquireCount () const
{
  return m_mibAcquireCount;
}

bool
LteUeRrc::IsPsmWakeMibState (State oldState) const
{
  return (oldState == IDLE_SUSPEND_PSM || oldState == CONNECTED_TAU);
}

void
LteUeRrc::WakeFromPsmForTest ()
{
  NS_LOG_FUNCTION (this);
  if (m_psmTimeout.IsPending ())
    {
      m_psmTimeout.Cancel ();
    }
  m_hasReceivedMibNb = false;
  m_resumePending = true;
  SwitchToState (IDLE_WAIT_MIB);
}

void
LteUeRrc::CompleteMibAcquireForTest ()
{
  NS_LOG_FUNCTION (this);
  if (m_state != IDLE_WAIT_MIB)
    {
      return;
    }
  if (m_mibAcquireTimeout.IsPending ())
    {
      m_mibAcquireTimeout.Cancel ();
    }
  m_hasReceivedMibNb = true;
  // Energy-only completion for the gate (full RA needs PHY/MAC).
  DoNotifyEnergyState (NbiotEnergyModel::PowerState::RRC_CONNECTED_IDLE);
}

void
LteUeRrc::EndMibAcquireDwell ()
{
  NS_LOG_FUNCTION (this);
  if (DoGetEnergyState () == NbiotEnergyModel::PowerState::RRC_CONNECTED_RECEIVING_NPDSCH)
    {
      DoNotifyEnergyState (NbiotEnergyModel::PowerState::RRC_CONNECTED_IDLE);
    }
}

void
LteUeRrc::OnMibAcquireDurationElapsed ()
{
  NS_LOG_FUNCTION (this);
  // P3.5b: after billed MIB dwell, continue the resume path. Air MIB-NB may not
  // arrive if the eNB still uses the LTE control TX helper; without this the UE
  // stays in IDLE_WAIT_MIB and holds the sparse 1 ms PHY clock until Stop.
  if (m_state != IDLE_WAIT_MIB || m_hasReceivedMibNb)
    {
      return;
    }
  // Keep UL armed across the post-PSM sync (needed for MSG3 after RAR).
  if (m_ulEarfcn != 0)
    {
      m_cphySapProvider.at (0)->ConfigureUplink (m_ulEarfcn, m_ulBandwidth);
    }
  NbIotRrcSap::MasterInformationBlockNb mib;
  DoRecvMasterInformationBlockNb (m_cellId, mib);
}

void
LteUeRrc::DoSendData (Ptr<Packet> packet, uint8_t bid)
{
  NS_LOG_FUNCTION (this << packet);
  m_ueNodeContext = Simulator::GetContext (); // UL data always enters in the UE node's context

  if(m_logging){
    LogDataTransmission();
  }
  uint32_t msg3offset = 5;
  if(m_edt){
    // TS 36.331 §5.3.3.1b: EDT only if expected MAC PDU ≤ edt-TBS (SIB2 per CE).
    // Oversized → legacy RA (no AS chunking).
    const uint16_t edtTbsBits = GetEdtTbsBitsForSizeCheck ();
    if ((packet->GetSize () + msg3offset) * 8 <= edtTbsBits)
      {
        m_useEdtPreamble = true;
      }
    else
      {
        m_useEdtPreamble = false;
      }
  }
  
  if (m_state == CONNECTED_NORMALLY){
    if (m_cdrxActive)
      {
        StopCdrxCycle ();
        DoNotifyEnergyState (NbiotEnergyModel::PowerState::RRC_CONNECTED_IDLE);
      }
    SendDataNb(packet, bid);
    ArmCdrxInactivityTimer ();
  } 
  else{
    m_packetStored.push_back(packet);
  }

  // PUR: skip NPRACH/MIB when valid config and payload fits (TS 36.331 §5.3.3.1c).
  // Oversized front SDU → do NOT fragment for PUR; fall through to resume/legacy RA.
  // Also require TA + RSRP validity (§5.3.3.19).
  if ((m_state == IDLE_SUSPEND_PSM || m_state == IDLE_SUSPEND_EDRX)
      && m_enablePur && m_purConfig.present && !m_purInProgress
      && !m_packetStored.empty ()
      && m_packetStored.front ()->GetSize () <= m_purConfig.maxPayloadBytes
      && IsPurTimingAndRsrpValid ())
    {
      if (m_state == IDLE_SUSPEND_PSM && m_psmTimeout.IsPending ())
        {
          m_psmTimeout.Cancel ();
        }
      if (m_state == IDLE_SUSPEND_EDRX && m_eDrxTimeout.IsPending ())
        {
          m_eDrxTimeout.Cancel ();
        }
      InitiateTransmissionUsingPur ();
      return;
    }

  if(m_state == IDLE_SUSPEND_PSM){
      if(!m_psmTimeout.IsExpired()){
        m_psmTimeout.Cancel();
      }
    //m_cphySapProvider.at(0)->StartUp();
    m_hasReceivedMibNb = false;
    m_resumePending = true;
    // Re-sync DL RX (AddRx / cellId) before waiting for MIB / later RAR.
    if (m_cellId != 0)
      {
        m_cphySapProvider.at (0)->SynchronizeWithEnb (m_cellId, m_dlEarfcn);
        // SynchronizeWithEnb clears UL config; restore so MSG3/NPUSCH can TX after RAR.
        if (m_ulEarfcn != 0)
          {
            m_cphySapProvider.at (0)->ConfigureUplink (m_ulEarfcn, m_ulBandwidth);
          }
      }
    SwitchToState(IDLE_WAIT_MIB); // After PSM UE hast to receive MIB again
  }
  else if(m_state == IDLE_SUSPEND_EDRX){
      if(!m_eDrxTimeout.IsExpired()){
        m_eDrxTimeout.Cancel();
      }
    StartConnectionNb(m_useEdtPreamble);
  }
}

void LteUeRrc::SendDataNb(Ptr<Packet> packet, uint8_t bid){
  uint8_t drbid = Bid2Drbid (bid);
  if (drbid != 0)
    {
      std::map<uint8_t, Ptr<LteDataRadioBearerInfo> >::iterator it =   m_drbMap.find (drbid);
      NS_ASSERT_MSG (it != m_drbMap.end (), "could not find bearer with drbid == " << drbid);

      LtePdcpSapProvider::TransmitPdcpSduParameters params;
      params.pdcpSdu = packet;
      params.rnti = m_rnti;
      params.lcid = it->second->m_logicalChannelIdentity;

      NS_LOG_LOGIC (this << " RNTI=" << m_rnti << " sending packet " << packet
                        << " on DRBID " << (uint32_t) drbid
                        << " (LCID " << (uint32_t) params.lcid << ")"
                        << " (" << packet->GetSize () << " bytes)");
      it->second->m_pdcp->GetLtePdcpSapProvider ()->TransmitPdcpSdu (params);
  }
}

void
LteUeRrc::DoDisconnect ()
{
  NS_LOG_FUNCTION (this);

  switch (m_state)
    {
    case IDLE_START:
    case IDLE_CELL_SEARCH:
    case IDLE_WAIT_MIB_SIB1:
    case IDLE_WAIT_MIB:
    case IDLE_WAIT_SIB1:
    case IDLE_CAMPED_NORMALLY:
      NS_LOG_INFO ("already disconnected");
      break;

    case IDLE_WAIT_SIB2:
    case IDLE_CONNECTING:
      NS_FATAL_ERROR ("cannot abort connection setup procedure");
      break;

    case CONNECTED_NORMALLY:
    case CONNECTED_HANDOVER:
    case CONNECTED_PHY_PROBLEM:
    case CONNECTED_REESTABLISHING:
      LeaveConnectedMode ();
      break;

    default: // i.e. IDLE_RANDOM_ACCESS
      NS_FATAL_ERROR ("method unexpected in state " << ToString (m_state));
      break;
    }
}

void
LteUeRrc::DoReceivePdcpSdu (LtePdcpSapUser::ReceivePdcpSduParameters params)
{
  NS_LOG_FUNCTION (this);
  m_asSapUser->RecvData (params.pdcpSdu);
}


void
LteUeRrc::DoSetTemporaryCellRnti (uint16_t rnti)
{
  NS_LOG_FUNCTION (this << rnti);
  m_rnti = rnti;
  m_srb0->m_rlc->SetRnti (m_rnti);
  m_cphySapProvider.at(0)->SetRnti (m_rnti);
}

void
LteUeRrc::DoNotifyRandomAccessSuccessful (bool edt)
{
  NS_LOG_FUNCTION (this << m_imsi << ToString (m_state));
  //m_randomAccessSuccessfulTrace (m_imsi, m_cellId, m_rnti);

  switch (m_state)
    {
    case IDLE_RANDOM_ACCESS:
      {
        // we just received a RAR with a T-C-RNTI and an UL grant
        // send RRC connection request as message 3 of the random access procedure 
        if(edt){
          SwitchToState(IDLE_EARLY_DATA_TRANSMISSION);
          NbIotRrcSap::RrcEarlyDataRequestNb msg;
          msg.sTmsiNb.mTmsi = m_imsi;
          msg.establishmentCauseNb = NbIotRrcSap::RrcEarlyDataRequestNb::EstablishmentCauseNb::moData;
          std::vector<Ptr<Packet>>::iterator next_packet = m_packetStored.begin();
          msg.dedicatedInfoNas = *next_packet;
          m_rrcSapUser->SendRrcEarlyDataRequestNb (msg); 
          m_connectionTimeout = Simulator::Schedule (m_t300,
                                                      &LteUeRrc::ConnectionTimeout,
                                                      this);
          
        }else{
          SwitchToState (IDLE_CONNECTING);
          if (m_resumeId == 0){ // Complete Connection Setup
            if(m_useEdtPreamble){
              // Send EDT
            }
            LteRrcSap::RrcConnectionRequest msg;
            msg.ueIdentity = m_imsi;
            // TS 36.331 SetupComplete ASN.1 is small; MAC estimate = header + PDCP/RLC.
            m_cmacSapProvider.at(0)->SetMsg5Buffer(kMsg5CompleteMacBytes);
            m_rrcSapUser->SendRrcConnectionRequest (msg); 
            m_connectionTimeout = Simulator::Schedule (m_t300,
                                                      &LteUeRrc::ConnectionTimeout,
                                                      this);
          }
          else{
            
            m_srb0->m_rlc->SetRnti(m_rnti);
            if(m_srb1 == nullptr){
              return;
            }
            m_srb1->m_rlc->SetRnti(m_rnti);
            m_srb1->m_pdcp->SetRnti(m_rnti);
            for(std::map<uint8_t, Ptr<LteDataRadioBearerInfo> >::iterator it =   m_drbMap.begin(); it != m_drbMap.end(); ++it){
              it->second->m_pdcp->SetRnti(m_rnti);
              it->second->m_rlc->SetRnti(m_rnti);
            }
    
            std::vector<Ptr<Packet>>::iterator next_packet = m_packetStored.begin();
            const uint32_t msg5size = kMsg5CompleteMacBytes;
            const uint32_t size_left_to_fill =
                (kNbIotUlMaxTbsBytes > msg5size) ? (kNbIotUlMaxTbsBytes - msg5size) : 0;

            if (m_cIotOpt && !m_packetStored.empty () &&
                (*next_packet)->GetSize () > 0 &&
                (*next_packet)->GetSize () <= size_left_to_fill)
              {
                m_cmacSapProvider.at(0)->SetMsg5Buffer(msg5size + (*next_packet)->GetSize());
              }
            else
              {
                m_cmacSapProvider.at(0)->SetMsg5Buffer(msg5size);
              }

            NbIotRrcSap::RrcConnectionResumeRequestNb msg;
            msg.resumeIdentity = m_resumeId;
            m_rrcSapUser->SendRrcConnectionResumeRequestNb(msg);
          }
        }
      }
      break;
    case CONNECTED_HANDOVER:
      {
        LteRrcSap::RrcConnectionReconfigurationCompleted msg;
        msg.rrcTransactionIdentifier = m_lastRrcTransactionIdentifier;
        m_rrcSapUser->SendRrcConnectionReconfigurationCompleted (msg);

        // 3GPP TS 36.331 section 5.5.6.1 Measurements related actions upon handover
        std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator measIdIt;
        for (measIdIt = m_varMeasConfig.measIdList.begin ();
             measIdIt != m_varMeasConfig.measIdList.end ();
             ++measIdIt)
          {
            VarMeasReportListClear (measIdIt->second.measId);
          }

        SwitchToState (CONNECTED_NORMALLY);
        m_cmacSapProvider.at (0)->NotifyConnectionSuccessful (); //RA successful during handover
        m_handoverEndOkTrace (m_imsi, m_cellId, m_rnti);
      }
      break;

    default:
      NS_FATAL_ERROR ("unexpected event in state " << ToString (m_state));
      break; 
    }
}

void
LteUeRrc::DoNotifyRandomAccessFailed ()
{
  NS_LOG_FUNCTION (this << m_imsi << ToString (m_state));
  m_randomAccessErrorTrace (m_imsi, m_cellId, m_rnti);

  switch (m_state)
    {
    case IDLE_RANDOM_ACCESS:
      {
        //SwitchToState (IDLE_CAMPED_NORMALLY);
        SwitchToState(IDLE_SUSPEND_PSM);
        m_asSapUser->NotifyConnectionFailed ();
        //std::cout << "I'm dead" << std::endl;
        if(m_logging){

        LogRA(false, m_connectStartTime);
        }

      }
      break;

    case CONNECTED_HANDOVER:
      {
        m_handoverEndErrorTrace (m_imsi, m_cellId, m_rnti);
        /**
         * \todo After a handover failure because of a random access failure,
         *       send an RRC Connection Re-establishment and switch to
         *       CONNECTED_REESTABLISHING state.
         */
      }
      break;

    default:
      NS_FATAL_ERROR ("unexpected event in state " << ToString (m_state));
      break;
    }
}


void
LteUeRrc::DoSetCsgWhiteList (uint32_t csgId)
{
  NS_LOG_FUNCTION (this << m_imsi << csgId);
  m_csgWhiteList = csgId;
}

void 
LteUeRrc::DoStartCellSelection (uint32_t dlEarfcn)
{
  NS_LOG_FUNCTION (this << m_imsi << dlEarfcn);
  NS_ASSERT_MSG (m_state == IDLE_START,
                 "cannot start cell selection from state " << ToString (m_state));
  m_dlEarfcn = dlEarfcn;
  m_cphySapProvider.at(0)->StartCellSearch (dlEarfcn);
  m_connectStartTime = Simulator::Now();
  SwitchToState (IDLE_CELL_SEARCH);
}

void 
LteUeRrc::DoForceCampedOnEnb (uint16_t cellId, uint32_t dlEarfcn)
{
  NS_LOG_FUNCTION (this << m_imsi << cellId << dlEarfcn);

  // Always (re)sync PHY so DL RX stays registered — important for AttachSuspended / PSM.
  m_cellId = cellId;
  m_dlEarfcn = dlEarfcn;
  m_cphySapProvider.at (0)->SynchronizeWithEnb (m_cellId, m_dlEarfcn);
  // SynchronizeWithEnb clears UL; restore if SIB2 UL params already known (CIoT resume).
  if (m_ulEarfcn != 0)
    {
      m_cphySapProvider.at (0)->ConfigureUplink (m_ulEarfcn, m_ulBandwidth);
    }

  switch (m_state)
    {
    case IDLE_START:
      SwitchToState (IDLE_WAIT_MIB);
      break;

    case IDLE_CELL_SEARCH:
    case IDLE_WAIT_MIB_SIB1:
    case IDLE_WAIT_SIB1:
      NS_FATAL_ERROR ("cannot abort cell selection " << ToString (m_state));
      break;

    case IDLE_WAIT_MIB:
    case IDLE_CAMPED_NORMALLY:
    case IDLE_WAIT_SIB2:
    case IDLE_RANDOM_ACCESS:
    case IDLE_CONNECTING:
    case IDLE_SUSPEND_PSM:
    case IDLE_SUSPEND_EDRX:
    case CONNECTED_TAU:
    case CONNECTED_NORMALLY:
    case CONNECTED_HANDOVER:
    case CONNECTED_PHY_PROBLEM:
    case CONNECTED_REESTABLISHING:
      NS_LOG_INFO ("force-camped on cell " << m_cellId << " from state " << ToString (m_state));
      break;

    default:
      NS_FATAL_ERROR ("unexpected event in state " << ToString (m_state));
      break;
    }

}

void
LteUeRrc::DoConnect ()
{
  NS_LOG_FUNCTION (this << m_imsi);
  switch (m_state)
    {
    case IDLE_START:
    case IDLE_CELL_SEARCH:
    case IDLE_WAIT_MIB_SIB1:
    case IDLE_WAIT_SIB1:
    case IDLE_WAIT_MIB:
      m_connectionPending = true;
      break;

    case IDLE_CAMPED_NORMALLY:
      m_connectionPending = true;
      SwitchToState (IDLE_WAIT_SIB2);
      break;

    case IDLE_WAIT_SIB2:
    case IDLE_RANDOM_ACCESS:
    case IDLE_CONNECTING:
      NS_LOG_INFO ("already connecting");
      break;

    case CONNECTED_NORMALLY:
    case CONNECTED_REESTABLISHING:
    case CONNECTED_HANDOVER:
      NS_LOG_INFO ("already connected");
      break;
    case IDLE_SUSPEND_EDRX:
      if(!m_eDrxTimeout.IsExpired()){
        m_eDrxTimeout.Cancel();
      }
      m_connectStartTime = Simulator::Now();
      break;
    case IDLE_SUSPEND_PSM:
    case CONNECTED_TAU:
      if(!m_psmTimeout.IsExpired()){
        m_psmTimeout.Cancel();
      }
      m_connectStartTime = Simulator::Now();
      m_resumePending = true;
      m_hasReceivedMibNb = false;
      if (m_cellId != 0)
        {
          m_cphySapProvider.at (0)->SynchronizeWithEnb (m_cellId, m_dlEarfcn);
          if (m_ulEarfcn != 0)
            {
              m_cphySapProvider.at (0)->ConfigureUplink (m_ulEarfcn, m_ulBandwidth);
            }
        }
      SwitchToState(IDLE_WAIT_MIB);
      break;
    default:
      NS_FATAL_ERROR ("unexpected event in state " << ToString (m_state));
      break;
    }
}



// CPHY SAP methods

void
LteUeRrc::DoRecvMasterInformationBlock (uint16_t cellId,
                                        LteRrcSap::MasterInformationBlock msg)
{ 
  m_dlBandwidth = msg.dlBandwidth;
  m_cphySapProvider.at(0)->SetDlBandwidth (msg.dlBandwidth);
  m_hasReceivedMib = true;
  m_mibReceivedTrace (m_imsi, m_cellId, m_rnti, cellId);

  switch (m_state)
    {
    case IDLE_WAIT_MIB:
      // manual attachment
      SwitchToState (IDLE_CAMPED_NORMALLY);
      break;

    case IDLE_WAIT_MIB_SIB1:
      // automatic attachment from Idle mode cell selection
      SwitchToState (IDLE_WAIT_SIB1);
      break;

    default:
      // do nothing extra
      break;
    }
}

void
LteUeRrc::DoRecvSystemInformationBlockType1 (uint16_t cellId,
                                             LteRrcSap::SystemInformationBlockType1 msg)
{
  NS_LOG_FUNCTION (this);
  switch (m_state)
    {
    case IDLE_WAIT_SIB1:
      NS_ASSERT_MSG (cellId == msg.cellAccessRelatedInfo.cellIdentity,
                     "Cell identity in SIB1 does not match with the originating cell");
      m_hasReceivedSib1 = true;
      m_lastSib1 = msg;
      m_sib1ReceivedTrace (m_imsi, m_cellId, m_rnti, cellId);
      EvaluateCellForSelection ();
      break;

    case IDLE_CAMPED_NORMALLY:
    case IDLE_RANDOM_ACCESS:
    case IDLE_CONNECTING:
    case CONNECTED_NORMALLY:
    case CONNECTED_HANDOVER:
    case CONNECTED_PHY_PROBLEM:
    case CONNECTED_REESTABLISHING:
      NS_ASSERT_MSG (cellId == msg.cellAccessRelatedInfo.cellIdentity,
                     "Cell identity in SIB1 does not match with the originating cell");
      m_hasReceivedSib1 = true;
      m_lastSib1 = msg;
      m_sib1ReceivedTrace (m_imsi, m_cellId, m_rnti, cellId);
      break;

    case IDLE_WAIT_MIB_SIB1:
      // MIB has not been received, so ignore this SIB1
      break;

    default: // e.g. IDLE_START, IDLE_CELL_SEARCH, IDLE_WAIT_MIB, IDLE_WAIT_SIB2
      // do nothing
      break;
    }
}

void
LteUeRrc::DoReportUeMeasurements (LteUeCphySapUser::UeMeasurementsParameters params)
{
  NS_LOG_FUNCTION (this);

  // layer 3 filtering does not apply in IDLE mode
  bool useLayer3Filtering = (m_state == CONNECTED_NORMALLY);
  bool triggering = true;
  std::vector <LteUeCphySapUser::UeMeasurementsElement>::iterator newMeasIt;
  for (newMeasIt = params.m_ueMeasurementsList.begin ();
       newMeasIt != params.m_ueMeasurementsList.end (); ++newMeasIt)
    {
      if (params.m_componentCarrierId != 0)
        {
          triggering = false; // report is triggered only when an event is on the primary carrier
          // in this case the measurement received is related to secondary carriers
          // measurements related to secondary carriers are saved on a different portion of memory
          SaveScellUeMeasurements (newMeasIt->m_cellId, newMeasIt->m_rsrp,
                                   newMeasIt->m_rsrq, useLayer3Filtering, 
                                   params.m_componentCarrierId );
        }
      else
        {
          SaveUeMeasurements (newMeasIt->m_cellId, newMeasIt->m_rsrp,
                              newMeasIt->m_rsrq, useLayer3Filtering);
        }
    }

  if (m_state == IDLE_CELL_SEARCH)
    {
      // start decoding BCH
      SynchronizeToStrongestCell ();
    }
  else
    {
      if (triggering)
        {
          std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator measIdIt;
          for (measIdIt = m_varMeasConfig.measIdList.begin ();
               measIdIt != m_varMeasConfig.measIdList.end (); ++measIdIt)
            {
              MeasurementReportTriggering (measIdIt->first);
             }
        }
    }

} // end of LteUeRrc::DoReportUeMeasurements

void
LteUeRrc::DoRecvMasterInformationBlockNb (uint16_t cellId,
                                        NbIotRrcSap::MasterInformationBlockNb msg)
{ 
  NS_LOG_FUNCTION(this);
  m_dlBandwidth = 1; // msg.dlBandwidth;
  m_cphySapProvider.at(0)->SetDlBandwidth (1);
  m_hasReceivedMibNb = true;
  m_mibReceivedTrace (m_imsi, m_cellId, m_rnti, cellId);

  if (m_mibAcquireTimeout.IsPending ())
    {
      m_mibAcquireTimeout.Cancel ();
      // Post-PSM wake: the DL dwell is billed for MibAcquireDuration, not until the
      // next energy event (which may be the NPRACH occasion, up to a period later).
      const Time left = m_mibWakeStart + m_mibAcquireDuration - Simulator::Now ();
      Simulator::Schedule (left.IsStrictlyPositive () ? left : Time (0),
                           &LteUeRrc::EndMibAcquireDwell, this);
    }

  switch (m_state)
    {
    case IDLE_WAIT_MIB:
      if(m_resumePending){
        // UE has to receive MIB after PSM for Random Access
        StartConnectionNb(m_useEdtPreamble);
      }
      else{
      // manual attachment
        SwitchToState (IDLE_CAMPED_NORMALLY);
      }
      break;

    case IDLE_WAIT_MIB_SIB1:
      // automatic attachment from Idle mode cell selection
      SwitchToState (IDLE_WAIT_SIB1);
      break;

    default:
      // do nothing extra
      break;
    }
}

void
LteUeRrc::DoRecvSystemInformationBlockType1Nb (uint16_t cellId,
                                             NbIotRrcSap::SystemInformationBlockType1Nb msg)
{
  NS_LOG_FUNCTION (this);
  switch (m_state)
    {
    case IDLE_WAIT_SIB1:
      NS_ASSERT_MSG(cellId == msg.cellAccessRelatedInfoNb.cellIdentity, "Cell identity in SIB1 does not match with the originating cell");
      m_hasReceivedSib1Nb = true;
      m_lastSib1Nb = msg;
      m_sib1ReceivedTrace (m_imsi, m_cellId, m_rnti, cellId);
      EvaluateCellForSelectionNb ();
      break;

    case IDLE_CAMPED_NORMALLY:
    case IDLE_RANDOM_ACCESS:
    case IDLE_CONNECTING:
    case CONNECTED_NORMALLY:
    case CONNECTED_HANDOVER:
    case CONNECTED_PHY_PROBLEM:
    case CONNECTED_REESTABLISHING:
      NS_ASSERT_MSG (cellId == msg.cellAccessRelatedInfoNb.cellIdentity, "Cell identity in SIB1 does not match with the originating cell");
      m_hasReceivedSib1Nb = true;
      m_lastSib1Nb = msg;
      m_sib1ReceivedTrace (m_imsi, m_cellId, m_rnti, cellId);
      break;

    case IDLE_WAIT_MIB_SIB1:
      // MIB has not been received, so ignore this SIB1
      break;

    default: // e.g. IDLE_START, IDLE_CELL_SEARCH, IDLE_WAIT_MIB, IDLE_WAIT_SIB2
      // do nothing
      break;
    }
}



// RRC SAP methods

void
LteUeRrc::DoCompleteSetup (LteUeRrcSapProvider::CompleteSetupParameters params)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);
  m_srb0->m_rlc->SetLteRlcSapUser (params.srb0SapUser);
  if (m_srb1)
    {
      m_srb1->m_pdcp->SetLtePdcpSapUser (params.srb1SapUser);
    }
}


void 
LteUeRrc::DoRecvSystemInformation (LteRrcSap::SystemInformation msg)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);

  if (msg.haveSib2)
    {
      switch (m_state)
        {
        case IDLE_CAMPED_NORMALLY:
        case IDLE_WAIT_SIB2:
        case IDLE_RANDOM_ACCESS:
        case IDLE_CONNECTING:
        case CONNECTED_NORMALLY:
        case CONNECTED_HANDOVER:
        case CONNECTED_PHY_PROBLEM:
        case CONNECTED_REESTABLISHING:
          m_hasReceivedSib2 = true;
          m_ulBandwidth = msg.sib2.freqInfo.ulBandwidth;
          m_ulEarfcn = msg.sib2.freqInfo.ulCarrierFreq;
          m_sib2ReceivedTrace (m_imsi, m_cellId, m_rnti);
          LteUeCmacSapProvider::RachConfig rc;
          rc.numberOfRaPreambles = msg.sib2.radioResourceConfigCommon.rachConfigCommon.preambleInfo.numberOfRaPreambles;
          rc.preambleTransMax = msg.sib2.radioResourceConfigCommon.rachConfigCommon.raSupervisionInfo.preambleTransMax;
          rc.raResponseWindowSize = msg.sib2.radioResourceConfigCommon.rachConfigCommon.raSupervisionInfo.raResponseWindowSize;
          rc.connEstFailCount = msg.sib2.radioResourceConfigCommon.rachConfigCommon.txFailParam.connEstFailCount;
          m_connEstFailCountLimit = rc.connEstFailCount;
          NS_ASSERT_MSG (m_connEstFailCountLimit > 0 && m_connEstFailCountLimit < 5,
                         "SIB2 msg contains wrong value "
                         << m_connEstFailCountLimit << "of connEstFailCount");
          m_cmacSapProvider.at (0)->ConfigureRach (rc);
          m_cphySapProvider.at (0)->ConfigureUplink (m_ulEarfcn, m_ulBandwidth);
          m_cphySapProvider.at (0)->ConfigureReferenceSignalPower (msg.sib2.radioResourceConfigCommon.pdschConfigCommon.referenceSignalPower);
          if (m_state == IDLE_WAIT_SIB2)
            {
              NS_ASSERT (m_connectionPending);
              StartConnection ();
            }
          break;

        default: // IDLE_START, IDLE_CELL_SEARCH, IDLE_WAIT_MIB, IDLE_WAIT_MIB_SIB1, IDLE_WAIT_SIB1
          // do nothing
          break;
        }
    }

}

void 
LteUeRrc::DoRecvSystemInformationNb (NbIotRrcSap::SystemInformationNb msg)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);


  if (msg.haveSib2)
    {
      switch (m_state)
        {
        case IDLE_CAMPED_NORMALLY:
        case IDLE_WAIT_SIB2:
        case IDLE_RANDOM_ACCESS:
        case IDLE_CONNECTING:
        case CONNECTED_NORMALLY:
        case CONNECTED_HANDOVER:
        case CONNECTED_PHY_PROBLEM:
        case CONNECTED_REESTABLISHING:
          m_hasReceivedSib2Nb = true;
          m_ulEarfcn = msg.sib2.freqInfo.ulCarrierFreq;
          // NB-IoT standalone carrier is 1 PRB. Legacy LENA-NB used 12 here, which
          // builds a different UL SpectrumModel than the eNB (CcHelper UlBandwidth=1)
          // and MultiModelSpectrumChannel then delivers a non-LTE params object → MSG3 lost.
          m_ulBandwidth = 1;
          m_sib2ReceivedTrace (m_imsi, m_cellId, m_rnti);
          m_rc = msg.sib2.radioResourceConfigCommon;
          
          //rc.numberOfRaPreambles = msg.sib2.radioResourceConfigCommon.rachConfigCommon.preambleInfo.numberOfRaPreambles;
          //rc.preambleTransMax = msg.sib2.radioResourceConfigCommon.rachConfigCommon.raSupervisionInfo.preambleTransMax;
          //rc.raResponseWindowSize = msg.sib2.radioResourceConfigCommon.rachConfigCommon.raSupervisionInfo.raResponseWindowSize;
          //rc.connEstFailCount = msg.sib2.radioResourceConfigCommon.rachConfigCommon.txFailParam.connEstFailCount;
          //m_connEstFailCountLimit = rc.connEstFailCount;
          //NS_ASSERT_MSG (m_connEstFailCountLimit > 0 && m_connEstFailCountLimit < 5,
          //               "SIB2 msg contains wrong value "
          //               << m_connEstFailCountLimit << "of connEstFailCount");
          m_cmacSapProvider.at (0)->ConfigureRadioResourceConfig(m_rc);
          m_cphySapProvider.at (0)->ConfigureUplink (m_ulEarfcn, m_ulBandwidth);
          m_cphySapProvider.at (0)->ConfigureReferenceSignalPower (msg.sib2.radioResourceConfigCommon.npdschConfigCommon.nrsPower);
          if (m_state == IDLE_WAIT_SIB2)
            {
              NS_ASSERT (m_connectionPending);
              StartConnectionNb (false);
            }
          break;

        default: // IDLE_START, IDLE_CELL_SEARCH, IDLE_WAIT_MIB, IDLE_WAIT_MIB_SIB1, IDLE_WAIT_SIB1
          // do nothing
          break;
        }
    }

}

void 
LteUeRrc::DoRecvRrcConnectionSetup (LteRrcSap::RrcConnectionSetup msg)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);
  switch (m_state)
    {
    case IDLE_EARLY_DATA_TRANSMISSION: // EDT fallback (TS 36.331 5.3.3.4): SDU still buffered
    case IDLE_CONNECTING:
      {
        if (m_state == IDLE_EARLY_DATA_TRANSMISSION)
          {
            // The EDT path does not rebind the radio bearers to the new C-RNTI (the
            // resume path does so on RA success); do it before using them.
            if (m_srb0 != nullptr)
              {
                m_srb0->m_rlc->SetRnti (m_rnti);
              }
            if (m_srb1 != nullptr)
              {
                m_srb1->m_rlc->SetRnti (m_rnti);
                m_srb1->m_pdcp->SetRnti (m_rnti);
              }
            for (auto& drb : m_drbMap)
              {
                drb.second->m_pdcp->SetRnti (m_rnti);
                drb.second->m_rlc->SetRnti (m_rnti);
              }
            // Msg5 (SetupComplete) was not announced to the MAC on the EDT path.
            m_cmacSapProvider.at (0)->SetMsg5Buffer (kMsg5CompleteMacBytes);
          }
        // TS 36.331 §5.3.3.4: Setup in response to ResumeRequest → discard AS context / resumeIdentity
        if (m_resumeId != 0)
          {
            NS_LOG_INFO ("P6.3: discarding resumeIdentity=" << m_resumeId
                                                           << " after RRCConnectionSetup fallback");
            m_resumeId = 0;
          }
        ApplyRadioResourceConfigDedicated (msg.radioResourceConfigDedicated);
        m_connEstFailCount = 0;
        m_connectionTimeout.Cancel ();
        SwitchToState (CONNECTED_NORMALLY);
        m_leaveConnectedMode = false;
        LteRrcSap::RrcConnectionSetupCompleted msg2;
        msg2.rrcTransactionIdentifier = msg.rrcTransactionIdentifier;
        m_rrcSapUser->SendRrcConnectionSetupCompleted (msg2);
        m_asSapUser->NotifyConnectionSuccessful ();
        m_cmacSapProvider.at (0)->NotifyConnectionSuccessful ();
        // Flush ALL UL SDUs buffered during suspend (a multi-packet wake buffers several).
        while (!m_packetStored.empty ())
          {
            SendDataNb (m_packetStored.front (), 1);
            m_packetStored.erase (m_packetStored.begin ());
          }
        m_connectionEstablishedTrace (m_imsi, m_cellId, m_rnti);
        NS_ABORT_MSG_IF (m_noOfSyncIndications > 0, "Sync indications should be zero "
                         "when a new RRC connection is established. Current value = " << (uint16_t) m_noOfSyncIndications);
      }
      break;

    default:
      NS_FATAL_ERROR ("method unexpected in state " << ToString (m_state));
      break;
    }
}

void 
LteUeRrc::DoRecvRrcEarlyDataCompleteNb(NbIotRrcSap::RrcEarlyDataCompleteNb msg){

  switch(m_state){
    case IDLE_EARLY_DATA_TRANSMISSION:
      {
        // Forward received message
        m_connEstFailCount = 0;
        m_connectionTimeout.Cancel ();
        // Return to Resume
        m_asSapUser->NotifyConnectionSuspended();
        if (!m_packetStored.empty ())
          {
            m_packetStored.erase (m_packetStored.begin ());
          }
        EnterIdleSuspend ();
        if (msg.dedicatedInfoNas != nullptr && msg.dedicatedInfoNas->GetSize() > 0){
          // The ideal RRC protocol delivers this message in the eNB's event context; the DL
          // NAS packet must reach the UE node in its own context (Node::ReceiveFromDevice).
          if (m_ueNodeContext != Simulator::NO_CONTEXT &&
              Simulator::GetContext () != m_ueNodeContext)
            {
              Simulator::ScheduleWithContext (m_ueNodeContext, Seconds (0),
                                              &LteAsSapUser::RecvData, m_asSapUser,
                                              msg.dedicatedInfoNas);
            }
          else
            {
              m_asSapUser->RecvData (msg.dedicatedInfoNas);
            }
        }
        // SDUs buffered while the EDT procedure was running must not be stranded:
        // start a new access for the next one (EDT again if it fits the EDT TBS,
        // otherwise the ordinary resume path).
        if (!m_packetStored.empty ()
            && (m_state == IDLE_SUSPEND_PSM || m_state == IDLE_SUSPEND_EDRX))
          {
            const uint32_t msg3offset = 5;
            m_useEdtPreamble =
                m_edt && (m_packetStored.front ()->GetSize () + msg3offset) * 8 <=
                             GetEdtTbsBitsForSizeCheck ();
            FallBackToResumeFromSuspend ("edtRemainder");
          }

      }
      break;
    default:
      break;
  }
}

void 
LteUeRrc::DoRecvRrcConnectionResumeNb (NbIotRrcSap::RrcConnectionResumeNb msg)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);
  switch (m_state)
    {
    case IDLE_CONNECTING:
      {
        //ApplyRadioResourceConfigDedicated (msg.radioResourceConfigDedicated);
        m_connEstFailCount = 0;
        m_connectionTimeout.Cancel ();
        SwitchToState (CONNECTED_NORMALLY);
        m_leaveConnectedMode = false;
        NbIotRrcSap::RrcConnectionResumeCompleteNb msg2;
        // we use DPR from 36.321 6.1.3.10
        // Piggyback room limited by Rel-13 max UL TBS (1000 bits), not Ethernet MTU.
        const uint32_t size_left_to_fill =
            (kNbIotUlMaxTbsBytes > kMsg5CompleteMacBytes)
                ? (kNbIotUlMaxTbsBytes - kMsg5CompleteMacBytes)
                : 0;
        std::vector<Ptr<Packet>>::iterator next_packet = m_packetStored.begin();
        msg2.rrcTransactionIdentifier = msg.rrcTransactionIdentifier;

        if(m_cIotOpt){
          if (!m_packetStored.empty () &&
              (*next_packet)->GetSize () > 0 &&
              (*next_packet)->GetSize () <= size_left_to_fill)
            {
              msg2.dedicatedInfoNas = m_packetStored.front();
              m_packetStored.erase(next_packet);
            }
          else if (!m_packetStored.empty ())
            {
              SendDataNb(m_packetStored.front(),1);
              m_packetStored.erase(next_packet);
              msg2.dedicatedInfoNas = Create<Packet>(0);
            }
          else
            {
              msg2.dedicatedInfoNas = Create<Packet>(0);
            }
        }else if (m_packetStored.size() > 0){
          SendDataNb(m_packetStored.front(),1);
          m_packetStored.erase(next_packet);
          msg2.dedicatedInfoNas = Create<Packet>(0);
        }else{
          msg2.dedicatedInfoNas = Create<Packet>(0);
        }

        // TS 36.321 §5.4.8 / 36.300 §7.3b: AS RAI only when no further UL data expected.
        // RAI travels in ResumeComplete here, so it may only be set when the last SDU rode
        // in this message: an SDU handed to the DRB is still in RLC and would be cut off by
        // the RAI-triggered suspend (the BSR-carried RAI after DRB data is not modelled;
        // such sessions fall back to the data-inactivity timer).
        const bool sduPiggybacked =
            msg2.dedicatedInfoNas != nullptr && msg2.dedicatedInfoNas->GetSize () > 0;
        msg2.rai = m_enableRai && m_packetStored.empty () && sduPiggybacked
                   && !NbIotHasMoreDataTag (msg2.dedicatedInfoNas);
        m_rrcSapUser->SendRrcConnectionResumeCompletedNb (msg2);
        m_asSapUser->NotifyConnectionSuccessful ();
        m_cmacSapProvider.at (0)->NotifyConnectionSuccessful ();
        // Remaining SDUs buffered during suspend go on the DRB now that the UE is
        // Connected (msg2.rai above was already false because the buffer was not empty).
        while (!m_packetStored.empty ())
          {
            SendDataNb (m_packetStored.front (), 1);
            m_packetStored.erase (m_packetStored.begin ());
          }
        // CIoT resume completes RA here (not via Reconfiguration); KPI reads RA.log.
        if (m_logging)
          {
            LogRA (true, Simulator::Now () - m_connectStartTime);
          }
        m_connectionEstablishedTrace (m_imsi, m_cellId, m_rnti);
        NS_ABORT_MSG_IF (m_noOfSyncIndications > 0, "Sync indications should be zero "
                         "when a new RRC connection is established. Current value = " << (uint16_t) m_noOfSyncIndications);
      }
      break;

    default:
      NS_FATAL_ERROR ("method unexpected in state " << ToString (m_state));
      break;
    }
}



void
LteUeRrc::DoRecvRrcConnectionReconfiguration (LteRrcSap::RrcConnectionReconfiguration msg)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);
  NS_LOG_INFO ("DoRecvRrcConnectionReconfiguration haveNonCriticalExtension:" << msg.haveNonCriticalExtension);
  switch (m_state)
    {
    case CONNECTED_NORMALLY:
      if (msg.haveMobilityControlInfo)
        {
          NS_LOG_INFO ("haveMobilityControlInfo == true");
          SwitchToState (CONNECTED_HANDOVER);
          if (m_radioLinkFailureDetected.IsPending ())
            {
              ResetRlfParams ();
            }
          const LteRrcSap::MobilityControlInfo& mci = msg.mobilityControlInfo;
          m_handoverStartTrace (m_imsi, m_cellId, m_rnti, mci.targetPhysCellId);
          //We should reset the MACs and PHYs for all the component carriers
          for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
            {
              m_cmacSapProvider.at(i)->Reset ();
              m_cphySapProvider.at(i)->Reset ();
            }
          m_ccmRrcSapProvider->Reset();
          StorePreviousCellId (m_cellId);
          m_cellId = mci.targetPhysCellId;
          NS_ASSERT (mci.haveCarrierFreq);
          NS_ASSERT (mci.haveCarrierBandwidth);
          m_cphySapProvider.at(0)->SynchronizeWithEnb (m_cellId, mci.carrierFreq.dlCarrierFreq);
          m_cphySapProvider.at(0)->SetDlBandwidth ( mci.carrierBandwidth.dlBandwidth);
          m_cphySapProvider.at(0)->ConfigureUplink (mci.carrierFreq.ulCarrierFreq, mci.carrierBandwidth.ulBandwidth);
          m_rnti = msg.mobilityControlInfo.newUeIdentity;
          m_srb0->m_rlc->SetRnti (m_rnti);
          NS_ASSERT_MSG (mci.haveRachConfigDedicated, "handover is only supported with non-contention-based random access procedure");
          m_cmacSapProvider.at(0)->StartNonContentionBasedRandomAccessProcedure (m_rnti, mci.rachConfigDedicated.raPreambleIndex, mci.rachConfigDedicated.raPrachMaskIndex);
          m_cphySapProvider.at(0)->SetRnti (m_rnti);
          m_lastRrcTransactionIdentifier = msg.rrcTransactionIdentifier;
          NS_ASSERT (msg.haveRadioResourceConfigDedicated);

          // we re-establish SRB1 by creating a new entity
          // note that we can't dispose the old entity now, because
          // it's in the current stack, so we would corrupt the stack
          // if we did so. Hence we schedule it for later disposal
          m_srb1Old = m_srb1;
          Simulator::ScheduleNow (&LteUeRrc::DisposeOldSrb1, this);
          m_srb1 = nullptr; // new instance will be be created within ApplyRadioResourceConfigDedicated

          m_drbMap.clear (); // dispose all DRBs
          ApplyRadioResourceConfigDedicated (msg.radioResourceConfigDedicated);
          if (msg.haveNonCriticalExtension)
            {
              NS_LOG_DEBUG (this << "RNTI " << m_rnti << " Handover. Configuring secondary carriers");
              ApplyRadioResourceConfigDedicatedSecondaryCarrier (msg.nonCriticalExtension);
            }

          if (msg.haveMeasConfig)
            {
              ApplyMeasConfig (msg.measConfig);
            }
          // RRC connection reconfiguration completed will be sent
          // after handover is complete
        }
      else
        {
          NS_LOG_INFO ("haveMobilityControlInfo == false");
          if (msg.haveNonCriticalExtension)
            {
              ApplyRadioResourceConfigDedicatedSecondaryCarrier (msg.nonCriticalExtension);
              NS_LOG_DEBUG (this << "RNTI " << m_rnti << " Configured for CA" );
            }
          if (msg.haveRadioResourceConfigDedicated)
            {
              ApplyRadioResourceConfigDedicated (msg.radioResourceConfigDedicated);
            } 
          if (msg.haveMeasConfig)
            {
              ApplyMeasConfig (msg.measConfig);
            }
          LteRrcSap::RrcConnectionReconfigurationCompleted msg2;
          msg2.rrcTransactionIdentifier = msg.rrcTransactionIdentifier;
          if(m_logging){
            LogRA(true, Simulator::Now()-m_connectStartTime);
          }
          m_rrcSapUser->SendRrcConnectionReconfigurationCompleted (msg2);
          m_connectionReconfigurationTrace (m_imsi, m_cellId, m_rnti);
        }
      break;

    default:
      NS_FATAL_ERROR ("method unexpected in state " << ToString (m_state));
      break;
    }
}

void 
LteUeRrc::DoRecvRrcConnectionReestablishment (LteRrcSap::RrcConnectionReestablishment msg)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);
  switch (m_state)
    {
    case CONNECTED_REESTABLISHING:
      {
        /**
         * \todo After receiving RRC Connection Re-establishment, stop timer
         *       T301, fire a new trace source, reply with RRC Connection
         *       Re-establishment Complete, and finally switch to
         *       CONNECTED_NORMALLY state. See Section 5.3.7.5 of 3GPP TS
         *       36.331.
         */
      }
      break;

    default:
      NS_FATAL_ERROR ("method unexpected in state " << ToString (m_state));
      break;
    }
}

void 
LteUeRrc::DoRecvRrcConnectionReestablishmentReject (LteRrcSap::RrcConnectionReestablishmentReject msg)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);
  switch (m_state)
    {
    case CONNECTED_REESTABLISHING:
      {
        /**
         * \todo After receiving RRC Connection Re-establishment Reject, stop
         *       timer T301. See Section 5.3.7.8 of 3GPP TS 36.331.
         */
        m_asSapUser->NotifyConnectionReleased (); // Inform upper layers
      }
      break;

    default:
      NS_FATAL_ERROR ("method unexpected in state " << ToString (m_state));
      break;
    }
}

void 
LteUeRrc::DoRecvRrcConnectionRelease (LteRrcSap::RrcConnectionRelease msg)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);
  /// \todo Currently not implemented, see Section 5.3.8 of 3GPP TS 36.331.
}

void 
LteUeRrc::DoRecvRrcConnectionReleaseNb (NbIotRrcSap::RrcConnectionReleaseNb msg)
{
  NS_LOG_FUNCTION (this << " RNTI " << m_rnti);
  if (msg.releaseCauseNb == NbIotRrcSap::RrcConnectionReleaseNb::ReleaseCauseNb::rrc_Suspend){
    m_asSapUser->NotifyConnectionSuspended();
    if (msg.resumeIdentity != 0){
      m_resumeId = msg.resumeIdentity;
    }
    if (msg.purConfig.present)
      {
        ConfigurePur (msg.purConfig);
      }
    EnterIdleSuspend ();
    return;

  }
  m_asSapUser->NotifyConnectionReleased();
  SwitchToState(IDLE_CAMPED_NORMALLY);
  
  /// \todo Currently not implemented, see Section 5.3.8 of 3GPP TS 36.331.
}

void 
LteUeRrc::DoRecvRrcConnectionReject (LteRrcSap::RrcConnectionReject msg)
{
  NS_LOG_FUNCTION (this);
  m_connectionTimeout.Cancel ();
  for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
    {
      m_cmacSapProvider.at(i)->Reset (); // reset the MAC
    }
  m_hasReceivedSib2 = false;         // invalidate the previously received SIB2
  SwitchToState (IDLE_CAMPED_NORMALLY);
  m_asSapUser->NotifyConnectionFailed ();  // inform upper layer
}

void
LteUeRrc::DoSetNumberOfComponentCarriers (uint16_t noOfComponentCarriers)
{
  NS_LOG_FUNCTION (this);
  m_numberOfComponentCarriers = noOfComponentCarriers;
}



void
LteUeRrc::SynchronizeToStrongestCell ()
{
  NS_LOG_FUNCTION (this);
  NS_ASSERT (m_state == IDLE_CELL_SEARCH);

  uint16_t maxRsrpCellId = 0;
  double maxRsrp = -std::numeric_limits<double>::infinity ();
  double minRsrp = -140.0; // Minimum RSRP in dBm a UE can report

  std::map<uint16_t, MeasValues>::iterator it;
  for (it = m_storedMeasValues.begin (); it != m_storedMeasValues.end (); it++)
    {
      /*
       * This block attempts to find a cell with strongest RSRP and has not
       * yet been identified as "acceptable cell".
       */
      if (maxRsrp < it->second.rsrp && it->second.rsrp > minRsrp)
        {
          std::set<uint16_t>::const_iterator itCell;
          itCell = m_acceptableCell.find (it->first);
          if (itCell == m_acceptableCell.end ())
            {
              maxRsrpCellId = it->first;
              maxRsrp = it->second.rsrp;
            }
        }
    }

  if (maxRsrpCellId == 0)
    {
      NS_LOG_WARN (this << " Cell search is unable to detect surrounding cell to attach to");
    }
  else
    {
      NS_LOG_LOGIC (this << " cell " << maxRsrpCellId
                         << " is the strongest untried surrounding cell");
      m_cphySapProvider.at(0)->SynchronizeWithEnb (maxRsrpCellId, m_dlEarfcn);
      SwitchToState (IDLE_WAIT_MIB_SIB1);
    }

} // end of void LteUeRrc::SynchronizeToStrongestCell ()

void
LteUeRrc::EvaluateCellForSelectionNb ()
{
  NS_LOG_FUNCTION (this);
  NS_ASSERT (m_state == IDLE_WAIT_SIB1);
  NS_ASSERT (m_hasReceivedMibNb);
  NS_ASSERT (m_hasReceivedSib1Nb);
  uint16_t cellId = m_lastSib1Nb.cellAccessRelatedInfoNb.cellIdentity;

  // Cell selection criteria evaluation

  bool isSuitableCell = false;
  bool isAcceptableCell = false;
  std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedMeasValues.find (cellId);
  double qRxLevMeas = storedMeasIt->second.rsrp;
  double qRxLevMin = EutranMeasurementMapping::IeValue2ActualQRxLevMin (m_lastSib1Nb.cellSelectionInfo.qRxLevMin);
  NS_LOG_LOGIC (this << " cell selection to cellId=" << cellId
                     << " qrxlevmeas=" << qRxLevMeas << " dBm"
                     << " qrxlevmin=" << qRxLevMin << " dBm");

  if (qRxLevMeas - qRxLevMin > 0)
    {
      isAcceptableCell = true;

      isSuitableCell = true;
    }

  // Cell selection decision

  if (isSuitableCell)
    {
      m_cellId = cellId;
      m_cphySapProvider.at(0)->SynchronizeWithEnb (cellId, m_dlEarfcn);
      m_cphySapProvider.at(0)->SetDlBandwidth (m_dlBandwidth);
      m_initialCellSelectionEndOkTrace (m_imsi, cellId);
      // Once the UE is connected, m_connectionPending is
      // set to false. So, when RLF occurs and UE performs
      // cell selection upon leaving RRC_CONNECTED state,
      // the following call to DoConnect will make the
      // m_connectionPending to be true again. Thus,
      // upon calling SwitchToState (IDLE_CAMPED_NORMALLY)
      // UE state is instantly change to IDLE_WAIT_SIB2.
      // This will make the UE to read the SIB2 message
      // and start random access.
      if (!m_connectionPending)
        {
          NS_LOG_DEBUG ("Calling DoConnect in state = " << ToString (m_state));
          DoConnect ();
        }
      SwitchToState (IDLE_CAMPED_NORMALLY);
    }
  else
    {
      // ignore the MIB and SIB1 received from this cell
      m_hasReceivedMib = false;
      m_hasReceivedSib1 = false;

      m_initialCellSelectionEndErrorTrace (m_imsi, cellId);

      if (isAcceptableCell)
        {
          /*
           * The cells inserted into this list will not be considered for
           * subsequent cell search attempt.
           */
          m_acceptableCell.insert (cellId);
        }

      SwitchToState (IDLE_CELL_SEARCH);
      SynchronizeToStrongestCell (); // retry to a different cell
    }

} // end of void LteUeRrc::EvaluateCellForSelection ()


void
LteUeRrc::EvaluateCellForSelection ()
{
  NS_LOG_FUNCTION (this);
  NS_ASSERT (m_state == IDLE_WAIT_SIB1);
  NS_ASSERT (m_hasReceivedMib);
  NS_ASSERT (m_hasReceivedSib1);
  uint16_t cellId = m_lastSib1.cellAccessRelatedInfo.cellIdentity;

  // Cell selection criteria evaluation

  bool isSuitableCell = false;
  bool isAcceptableCell = false;
  std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedMeasValues.find (cellId);
  double qRxLevMeas = storedMeasIt->second.rsrp;
  double qRxLevMin = EutranMeasurementMapping::IeValue2ActualQRxLevMin (m_lastSib1.cellSelectionInfo.qRxLevMin);
  NS_LOG_LOGIC (this << " cell selection to cellId=" << cellId
                     << " qrxlevmeas=" << qRxLevMeas << " dBm"
                     << " qrxlevmin=" << qRxLevMin << " dBm");

  if (qRxLevMeas - qRxLevMin > 0)
    {
      isAcceptableCell = true;

      uint32_t cellCsgId = m_lastSib1.cellAccessRelatedInfo.csgIdentity;
      bool cellCsgIndication = m_lastSib1.cellAccessRelatedInfo.csgIndication;

      isSuitableCell = (cellCsgIndication == false) || (cellCsgId == m_csgWhiteList);

      NS_LOG_LOGIC (this << " csg(ue/cell/indication)=" << m_csgWhiteList << "/"
                         << cellCsgId << "/" << cellCsgIndication);
    }

  // Cell selection decision

  if (isSuitableCell)
    {
      m_cellId = cellId;
      m_cphySapProvider.at(0)->SynchronizeWithEnb (cellId, m_dlEarfcn);
      m_cphySapProvider.at(0)->SetDlBandwidth (m_dlBandwidth);
      m_initialCellSelectionEndOkTrace (m_imsi, cellId);
      // Once the UE is connected, m_connectionPending is
      // set to false. So, when RLF occurs and UE performs
      // cell selection upon leaving RRC_CONNECTED state,
      // the following call to DoConnect will make the
      // m_connectionPending to be true again. Thus,
      // upon calling SwitchToState (IDLE_CAMPED_NORMALLY)
      // UE state is instantly change to IDLE_WAIT_SIB2.
      // This will make the UE to read the SIB2 message
      // and start random access.
      if (!m_connectionPending)
        {
          NS_LOG_DEBUG ("Calling DoConnect in state = " << ToString (m_state));
          DoConnect ();
        }
      SwitchToState (IDLE_CAMPED_NORMALLY);
    }
  else
    {
      // ignore the MIB and SIB1 received from this cell
      m_hasReceivedMib = false;
      m_hasReceivedSib1 = false;

      m_initialCellSelectionEndErrorTrace (m_imsi, cellId);

      if (isAcceptableCell)
        {
          /*
           * The cells inserted into this list will not be considered for
           * subsequent cell search attempt.
           */
          m_acceptableCell.insert (cellId);
        }

      SwitchToState (IDLE_CELL_SEARCH);
      SynchronizeToStrongestCell (); // retry to a different cell
    }

} // end of void LteUeRrc::EvaluateCellForSelection ()


void
LteUeRrc::ApplyRadioResourceConfigDedicatedSecondaryCarrier (LteRrcSap::NonCriticalExtensionConfiguration nonCec)
{
  NS_LOG_FUNCTION (this);

  m_sCellToAddModList = nonCec.sCellsToAddModList;

  for(std::list<LteRrcSap::SCellToAddMod>::iterator it = nonCec.sCellsToAddModList.begin(); it!=nonCec.sCellsToAddModList.end(); it++)
    {
      LteRrcSap::SCellToAddMod scell = *it;
      uint8_t ccId = scell.sCellIndex;


      uint16_t physCellId = scell.cellIdentification.physCellId;
      uint16_t ulBand = scell.radioResourceConfigCommonSCell.ulConfiguration.ulFreqInfo.ulBandwidth;
      uint32_t ulEarfcn = scell.radioResourceConfigCommonSCell.ulConfiguration.ulFreqInfo.ulCarrierFreq;
      uint16_t dlBand = scell.radioResourceConfigCommonSCell.nonUlConfiguration.dlBandwidth;
      uint32_t dlEarfcn = scell.cellIdentification.dlCarrierFreq;
      uint8_t txMode = scell.radioResourceConfigDedicateSCell.physicalConfigDedicatedSCell.antennaInfo.transmissionMode;
      uint8_t srsIndex = scell.radioResourceConfigDedicateSCell.physicalConfigDedicatedSCell.soundingRsUlConfigDedicated.srsConfigIndex;

      m_cphySapProvider.at (ccId)->SynchronizeWithEnb (physCellId, dlEarfcn);
      m_cphySapProvider.at (ccId)->SetDlBandwidth (dlBand);
      m_cphySapProvider.at (ccId)->ConfigureUplink (ulEarfcn, ulBand);
      m_cphySapProvider.at (ccId)->ConfigureReferenceSignalPower (scell.radioResourceConfigCommonSCell.nonUlConfiguration.pdschConfigCommon.referenceSignalPower);
      m_cphySapProvider.at (ccId)->SetTransmissionMode (txMode);
      m_cphySapProvider.at (ccId)->SetRnti(m_rnti);
      m_cmacSapProvider.at (ccId)->SetRnti(m_rnti);
      // update PdschConfigDedicated (i.e. P_A value)
      LteRrcSap::PdschConfigDedicated pdschConfigDedicated = scell.radioResourceConfigDedicateSCell.physicalConfigDedicatedSCell.pdschConfigDedicated;
      double paDouble = LteRrcSap::ConvertPdschConfigDedicated2Double (pdschConfigDedicated);
      m_cphySapProvider.at (ccId)->SetPa (paDouble);
      m_cphySapProvider.at (ccId)->SetSrsConfigurationIndex (srsIndex);
    }

  m_sCarrierConfiguredTrace (this, m_sCellToAddModList);
}

void 
LteUeRrc::ApplyRadioResourceConfigDedicated (LteRrcSap::RadioResourceConfigDedicated rrcd)
{
  NS_LOG_FUNCTION (this);
  const struct LteRrcSap::PhysicalConfigDedicated& pcd = rrcd.physicalConfigDedicated;

  if (pcd.haveAntennaInfoDedicated)
    {
      m_cphySapProvider.at(0)->SetTransmissionMode (pcd.antennaInfo.transmissionMode);
    }
  if (pcd.haveSoundingRsUlConfigDedicated)
    {
      m_cphySapProvider.at(0)->SetSrsConfigurationIndex (pcd.soundingRsUlConfigDedicated.srsConfigIndex);
    }

  if (pcd.havePdschConfigDedicated)
    {
      // update PdschConfigDedicated (i.e. P_A value)
      m_pdschConfigDedicated = pcd.pdschConfigDedicated;
      double paDouble = LteRrcSap::ConvertPdschConfigDedicated2Double (m_pdschConfigDedicated);
      m_cphySapProvider.at(0)->SetPa (paDouble);
    }

  std::list<LteRrcSap::SrbToAddMod>::const_iterator stamIt = rrcd.srbToAddModList.begin ();
  if (stamIt != rrcd.srbToAddModList.end ())
    {
      if (m_srb1 == nullptr)
        {
          // SRB1 not setup yet        
          NS_ASSERT_MSG ((m_state == IDLE_CONNECTING) || (m_state == CONNECTED_HANDOVER), 
                         "unexpected state " << ToString (m_state));
          NS_ASSERT_MSG (stamIt->srbIdentity == 1, "only SRB1 supported");

          const uint8_t lcid = 1; // fixed LCID for SRB1

          Ptr<LteRlc> rlc = CreateObject<LteRlcAm> ();
          rlc->SetLteMacSapProvider (m_macSapProvider);
          rlc->SetRnti (m_rnti);
          rlc->SetLcId (lcid);      

          Ptr<LtePdcp> pdcp = CreateObject<LtePdcp> ();
          pdcp->SetRnti (m_rnti);
          pdcp->SetLcId (lcid);
          pdcp->SetLtePdcpSapUser (m_drbPdcpSapUser);
          pdcp->SetLteRlcSapProvider (rlc->GetLteRlcSapProvider ());
          rlc->SetLteRlcSapUser (pdcp->GetLteRlcSapUser ());

          m_srb1 = CreateObject<LteSignalingRadioBearerInfo> ();
          m_srb1->m_rlc = rlc;
          m_srb1->m_pdcp = pdcp;
          m_srb1->m_srbIdentity = 1;
          m_srb1CreatedTrace (m_imsi, m_cellId, m_rnti);

          m_srb1->m_logicalChannelConfig.priority = stamIt->logicalChannelConfig.priority;
          m_srb1->m_logicalChannelConfig.prioritizedBitRateKbps = stamIt->logicalChannelConfig.prioritizedBitRateKbps;
          m_srb1->m_logicalChannelConfig.bucketSizeDurationMs = stamIt->logicalChannelConfig.bucketSizeDurationMs;
          m_srb1->m_logicalChannelConfig.logicalChannelGroup = stamIt->logicalChannelConfig.logicalChannelGroup;

          struct LteUeCmacSapProvider::LogicalChannelConfig lcConfig;
          lcConfig.priority = stamIt->logicalChannelConfig.priority;
          lcConfig.prioritizedBitRateKbps = stamIt->logicalChannelConfig.prioritizedBitRateKbps;
          lcConfig.bucketSizeDurationMs = stamIt->logicalChannelConfig.bucketSizeDurationMs;
          lcConfig.logicalChannelGroup = stamIt->logicalChannelConfig.logicalChannelGroup;
          LteMacSapUser* msu = m_ccmRrcSapProvider->ConfigureSignalBearer(lcid, lcConfig, rlc->GetLteMacSapUser ());
          m_cmacSapProvider.at (0)->AddLc (lcid, lcConfig, msu);
          ++stamIt;
          NS_ASSERT_MSG (stamIt == rrcd.srbToAddModList.end (), "at most one SrbToAdd supported");
          
          LteUeRrcSapUser::SetupParameters ueParams;
          ueParams.srb0SapProvider = m_srb0->m_rlc->GetLteRlcSapProvider ();
          ueParams.srb1SapProvider = m_srb1->m_pdcp->GetLtePdcpSapProvider ();
          m_rrcSapUser->Setup (ueParams);
        }
      else
        {
          NS_LOG_INFO ("request to modify SRB1 (skipping as currently not implemented)");
          // would need to modify m_srb1, and then propagate changes to the MAC
        }
    }


  std::list<LteRrcSap::DrbToAddMod>::const_iterator dtamIt;
  for (dtamIt = rrcd.drbToAddModList.begin ();
       dtamIt != rrcd.drbToAddModList.end ();
       ++dtamIt)
    {
      NS_LOG_INFO (this << " IMSI " << m_imsi << " adding/modifying DRBID " << (uint32_t) dtamIt->drbIdentity << " LC " << (uint32_t) dtamIt->logicalChannelIdentity);
      NS_ASSERT_MSG (dtamIt->logicalChannelIdentity > 2, "LCID value " << dtamIt->logicalChannelIdentity << " is reserved for SRBs");

      std::map<uint8_t, Ptr<LteDataRadioBearerInfo> >::iterator drbMapIt = m_drbMap.find (dtamIt->drbIdentity);
      if (drbMapIt == m_drbMap.end ())
        {
          NS_LOG_INFO ("New Data Radio Bearer");
        
          TypeId rlcTypeId;
          if (m_useRlcSm)
            {
              rlcTypeId = LteRlcSm::GetTypeId ();
            }
          else
            {
              switch (dtamIt->rlcConfig.choice)
                {
                case LteRrcSap::RlcConfig::AM: 
                  rlcTypeId = LteRlcAm::GetTypeId ();
                  break;
          
                case LteRrcSap::RlcConfig::UM_BI_DIRECTIONAL: 
                  rlcTypeId = LteRlcUm::GetTypeId ();
                  break;
          
                default:
                  NS_FATAL_ERROR ("unsupported RLC configuration");
                  break;                
                }
            }
  
          ObjectFactory rlcObjectFactory;
          rlcObjectFactory.SetTypeId (rlcTypeId);
          Ptr<LteRlc> rlc = rlcObjectFactory.Create ()->GetObject<LteRlc> ();
          rlc->SetLteMacSapProvider (m_macSapProvider);
          rlc->SetRnti (m_rnti);
          rlc->SetLcId (dtamIt->logicalChannelIdentity);

          Ptr<LteDataRadioBearerInfo> drbInfo = CreateObject<LteDataRadioBearerInfo> ();
          drbInfo->m_rlc = rlc;
          drbInfo->m_epsBearerIdentity = dtamIt->epsBearerIdentity;
          drbInfo->m_logicalChannelIdentity = dtamIt->logicalChannelIdentity;
          drbInfo->m_drbIdentity = dtamIt->drbIdentity;
 
          // we need PDCP only for real RLC, i.e., RLC/UM or RLC/AM
          // if we are using RLC/SM we don't care of anything above RLC
          if (rlcTypeId != LteRlcSm::GetTypeId ())
            {
              Ptr<LtePdcp> pdcp = CreateObject<LtePdcp> ();
              pdcp->SetRnti (m_rnti);
              pdcp->SetLcId (dtamIt->logicalChannelIdentity);
              pdcp->SetLtePdcpSapUser (m_drbPdcpSapUser);
              pdcp->SetLteRlcSapProvider (rlc->GetLteRlcSapProvider ());
              rlc->SetLteRlcSapUser (pdcp->GetLteRlcSapUser ());
              drbInfo->m_pdcp = pdcp;
            }

          m_bid2DrbidMap[dtamIt->epsBearerIdentity] = dtamIt->drbIdentity;
  
          m_drbMap.insert (std::pair<uint8_t, Ptr<LteDataRadioBearerInfo> > (dtamIt->drbIdentity, drbInfo));

          m_drbCreatedTrace (m_imsi, m_cellId, m_rnti, dtamIt->drbIdentity);


          struct LteUeCmacSapProvider::LogicalChannelConfig lcConfig;
          lcConfig.priority = dtamIt->logicalChannelConfig.priority;
          lcConfig.prioritizedBitRateKbps = dtamIt->logicalChannelConfig.prioritizedBitRateKbps;
          lcConfig.bucketSizeDurationMs = dtamIt->logicalChannelConfig.bucketSizeDurationMs;
          lcConfig.logicalChannelGroup = dtamIt->logicalChannelConfig.logicalChannelGroup;

          NS_LOG_DEBUG (this << " UE RRC RNTI " << m_rnti << " Number Of Component Carriers "<<m_numberOfComponentCarriers<< " lcID " << (uint16_t) dtamIt->logicalChannelIdentity);
          //Call AddLc of UE component carrier manager
          std::vector <LteUeCcmRrcSapProvider::LcsConfig> lcOnCcMapping = m_ccmRrcSapProvider->AddLc (dtamIt->logicalChannelIdentity, lcConfig, rlc->GetLteMacSapUser ());

         NS_LOG_DEBUG ("Size of lcOnCcMapping vector "<<lcOnCcMapping.size());
         std::vector<LteUeCcmRrcSapProvider::LcsConfig>::iterator itLcOnCcMapping = lcOnCcMapping.begin ();
         NS_ASSERT_MSG (itLcOnCcMapping != lcOnCcMapping.end (), "Component carrier manager failed to add LC for data radio bearer");

         for (itLcOnCcMapping = lcOnCcMapping.begin (); itLcOnCcMapping != lcOnCcMapping.end (); ++itLcOnCcMapping)
           {
             NS_LOG_DEBUG ("RNTI " << m_rnti
                           << " LCG id " << (uint16_t) itLcOnCcMapping->lcConfig.logicalChannelGroup
                           << " ComponentCarrierId " << (uint16_t) itLcOnCcMapping->componentCarrierId);
             uint8_t index = itLcOnCcMapping->componentCarrierId;
             LteUeCmacSapProvider::LogicalChannelConfig lcConfigFromCcm = itLcOnCcMapping->lcConfig;
             LteMacSapUser *msu = itLcOnCcMapping->msu;
             m_cmacSapProvider.at (index)->AddLc (dtamIt->logicalChannelIdentity, lcConfigFromCcm, msu);
           }

          rlc->Initialize ();
        }
      else
        {
          NS_LOG_INFO ("request to modify existing DRBID");
          Ptr<LteDataRadioBearerInfo> drbInfo = drbMapIt->second;
          /// \todo currently not implemented. Would need to modify drbInfo, and then propagate changes to the MAC
        }
    }
  
  std::list<uint8_t>::iterator dtdmIt;
  for (dtdmIt = rrcd.drbToReleaseList.begin ();
       dtdmIt != rrcd.drbToReleaseList.end ();
       ++dtdmIt)
    {
      uint8_t drbid = *dtdmIt;
      NS_LOG_INFO (this << " IMSI " << m_imsi << " releasing DRB " << (uint32_t) drbid);
      std::map<uint8_t, Ptr<LteDataRadioBearerInfo> >::iterator it =   m_drbMap.find (drbid);
      NS_ASSERT_MSG (it != m_drbMap.end (), "could not find bearer with given lcid");
      m_drbMap.erase (it);      
      m_bid2DrbidMap.erase (drbid);
      //Remove LCID
      for (uint32_t i = 0; i < m_numberOfComponentCarriers; i++)
       {
         m_cmacSapProvider.at (i)->RemoveLc (drbid + 2);
       }
    }
}


void 
LteUeRrc::ApplyMeasConfig (LteRrcSap::MeasConfig mc)
{
  NS_LOG_FUNCTION (this);

  // perform the actions specified in 3GPP TS 36.331 section 5.5.2.1 

  // 3GPP TS 36.331 section 5.5.2.4 Measurement object removal
  for (std::list<uint8_t>::iterator it = mc.measObjectToRemoveList.begin ();
       it !=  mc.measObjectToRemoveList.end ();
       ++it)
    {
      uint8_t measObjectId = *it;
      NS_LOG_LOGIC (this << " deleting measObjectId " << (uint32_t)  measObjectId);
      m_varMeasConfig.measObjectList.erase (measObjectId);
      std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator measIdIt = m_varMeasConfig.measIdList.begin ();
      while (measIdIt != m_varMeasConfig.measIdList.end ())
        {
          if (measIdIt->second.measObjectId == measObjectId)
            {
              uint8_t measId = measIdIt->second.measId;
              NS_ASSERT (measId == measIdIt->first);
              NS_LOG_LOGIC (this << " deleting measId " << (uint32_t) measId << " because referring to measObjectId " << (uint32_t)  measObjectId);
              // note: postfix operator preserves iterator validity
              m_varMeasConfig.measIdList.erase (measIdIt++);
              VarMeasReportListClear (measId);
            }
          else
            {
              ++measIdIt;
            }
        }

    }

  // 3GPP TS 36.331 section 5.5.2.5  Measurement object addition/ modification
  for (std::list<LteRrcSap::MeasObjectToAddMod>::iterator it = mc.measObjectToAddModList.begin ();
       it !=  mc.measObjectToAddModList.end ();
       ++it)
    {
      // simplifying assumptions
      NS_ASSERT_MSG (it->measObjectEutra.cellsToRemoveList.empty (), "cellsToRemoveList not supported");
      NS_ASSERT_MSG (it->measObjectEutra.cellsToAddModList.empty (), "cellsToAddModList not supported");
      NS_ASSERT_MSG (it->measObjectEutra.cellsToRemoveList.empty (), "blackCellsToRemoveList not supported");
      NS_ASSERT_MSG (it->measObjectEutra.blackCellsToAddModList.empty (), "blackCellsToAddModList not supported");
      NS_ASSERT_MSG (it->measObjectEutra.haveCellForWhichToReportCGI == false, "cellForWhichToReportCGI is not supported");

      uint8_t measObjectId = it->measObjectId;
      std::map<uint8_t, LteRrcSap::MeasObjectToAddMod>::iterator measObjectIt = m_varMeasConfig.measObjectList.find (measObjectId);
      if (measObjectIt != m_varMeasConfig.measObjectList.end ())
        {
          NS_LOG_LOGIC ("measObjectId " << (uint32_t) measObjectId << " exists, updating entry");
          measObjectIt->second = *it;
          for (std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator measIdIt 
                 = m_varMeasConfig.measIdList.begin ();
               measIdIt != m_varMeasConfig.measIdList.end ();
               ++measIdIt)
            {
              if (measIdIt->second.measObjectId == measObjectId)
                {
                  uint8_t measId = measIdIt->second.measId;
                  NS_LOG_LOGIC (this << " found measId " << (uint32_t) measId << " referring to measObjectId " << (uint32_t)  measObjectId);
                  VarMeasReportListClear (measId);
                }
            }
        }
      else
        {
          NS_LOG_LOGIC ("measObjectId " << (uint32_t) measObjectId << " is new, adding entry");
          m_varMeasConfig.measObjectList[measObjectId] = *it;
        }

    }

  // 3GPP TS 36.331 section 5.5.2.6 Reporting configuration removal
  for (std::list<uint8_t>::iterator it = mc.reportConfigToRemoveList.begin ();
       it !=  mc.reportConfigToRemoveList.end ();
       ++it)
    {
      uint8_t reportConfigId = *it;
      NS_LOG_LOGIC (this << " deleting reportConfigId " << (uint32_t)  reportConfigId);
      m_varMeasConfig.reportConfigList.erase (reportConfigId);
      std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator measIdIt = m_varMeasConfig.measIdList.begin ();
      while (measIdIt != m_varMeasConfig.measIdList.end ())
        {
          if (measIdIt->second.reportConfigId == reportConfigId)
            {
              uint8_t measId = measIdIt->second.measId;
              NS_ASSERT (measId == measIdIt->first);
              NS_LOG_LOGIC (this << " deleting measId " << (uint32_t) measId << " because referring to reportConfigId " << (uint32_t)  reportConfigId);
              // note: postfix operator preserves iterator validity
              m_varMeasConfig.measIdList.erase (measIdIt++);
              VarMeasReportListClear (measId);
            }
          else
            {
              ++measIdIt;
            }
        }

    }

  // 3GPP TS 36.331 section 5.5.2.7 Reporting configuration addition/ modification
  for (std::list<LteRrcSap::ReportConfigToAddMod>::iterator it = mc.reportConfigToAddModList.begin ();
       it !=  mc.reportConfigToAddModList.end ();
       ++it)
    {
      // simplifying assumptions
      NS_ASSERT_MSG (it->reportConfigEutra.triggerType == LteRrcSap::ReportConfigEutra::EVENT,
                     "only trigger type EVENT is supported");

      uint8_t reportConfigId = it->reportConfigId;
      std::map<uint8_t, LteRrcSap::ReportConfigToAddMod>::iterator reportConfigIt = m_varMeasConfig.reportConfigList.find (reportConfigId);
      if (reportConfigIt != m_varMeasConfig.reportConfigList.end ())
        {
          NS_LOG_LOGIC ("reportConfigId " << (uint32_t) reportConfigId << " exists, updating entry");
          m_varMeasConfig.reportConfigList[reportConfigId] = *it;
          for (std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator measIdIt 
                 = m_varMeasConfig.measIdList.begin ();
               measIdIt != m_varMeasConfig.measIdList.end ();
               ++measIdIt)
            {
              if (measIdIt->second.reportConfigId == reportConfigId)
                {
                  uint8_t measId = measIdIt->second.measId;
                  NS_LOG_LOGIC (this << " found measId " << (uint32_t) measId << " referring to reportConfigId " << (uint32_t)  reportConfigId);
                  VarMeasReportListClear (measId);
                }
            }
        }
      else
        {
          NS_LOG_LOGIC ("reportConfigId " << (uint32_t) reportConfigId << " is new, adding entry");
          m_varMeasConfig.reportConfigList[reportConfigId] = *it;
        }

    }

  // 3GPP TS 36.331 section 5.5.2.8 Quantity configuration
  if (mc.haveQuantityConfig)
    {
      NS_LOG_LOGIC (this << " setting quantityConfig");
      m_varMeasConfig.quantityConfig = mc.quantityConfig;
      //Convey the filter coefficient to PHY layer so it can configure the power control parameter
      for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
        {
          m_cphySapProvider.at (i)->SetRsrpFilterCoefficient (mc.quantityConfig.filterCoefficientRSRP);
        }
      // we calculate here the coefficient a used for Layer 3 filtering, see 3GPP TS 36.331 section 5.5.3.2
      m_varMeasConfig.aRsrp = std::pow (0.5, mc.quantityConfig.filterCoefficientRSRP / 4.0);
      m_varMeasConfig.aRsrq = std::pow (0.5, mc.quantityConfig.filterCoefficientRSRQ / 4.0);
      NS_LOG_LOGIC (this << " new filter coefficients: aRsrp=" << m_varMeasConfig.aRsrp << ", aRsrq=" << m_varMeasConfig.aRsrq);

      for (std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator measIdIt
             = m_varMeasConfig.measIdList.begin ();
           measIdIt != m_varMeasConfig.measIdList.end ();
           ++measIdIt)
        {
          VarMeasReportListClear (measIdIt->second.measId);
        }
    }

  // 3GPP TS 36.331 section 5.5.2.2 Measurement identity removal
  for (std::list<uint8_t>::iterator it = mc.measIdToRemoveList.begin ();
       it !=  mc.measIdToRemoveList.end ();
       ++it)
    {
      uint8_t measId = *it;
      NS_LOG_LOGIC (this << " deleting measId " << (uint32_t) measId);
      m_varMeasConfig.measIdList.erase (measId);
      VarMeasReportListClear (measId);

      // removing time-to-trigger queues
      m_enteringTriggerQueue.erase (measId);
      m_leavingTriggerQueue.erase (measId);
    }

  // 3GPP TS 36.331 section 5.5.2.3 Measurement identity addition/ modification
  for (std::list<LteRrcSap::MeasIdToAddMod>::iterator it = mc.measIdToAddModList.begin ();
       it !=  mc.measIdToAddModList.end ();
       ++it)
    {
      NS_LOG_LOGIC (this << " measId " << (uint32_t) it->measId
                         << " (measObjectId=" << (uint32_t) it->measObjectId
                         << ", reportConfigId=" << (uint32_t) it->reportConfigId
                         << ")");
      NS_ASSERT (m_varMeasConfig.measObjectList.find (it->measObjectId)
                 != m_varMeasConfig.measObjectList.end ());
      NS_ASSERT (m_varMeasConfig.reportConfigList.find (it->reportConfigId)
                 != m_varMeasConfig.reportConfigList.end ());
      m_varMeasConfig.measIdList[it->measId] = *it; // side effect: create new entry if not exists
      std::map<uint8_t, VarMeasReport>::iterator measReportIt = m_varMeasReportList.find (it->measId);
      if (measReportIt != m_varMeasReportList.end ())
        {
          measReportIt->second.periodicReportTimer.Cancel ();
          m_varMeasReportList.erase (measReportIt);
        }
      NS_ASSERT (m_varMeasConfig.reportConfigList.find (it->reportConfigId)
                 ->second.reportConfigEutra.triggerType != LteRrcSap::ReportConfigEutra::PERIODICAL);

      // new empty queues for time-to-trigger
      std::list<PendingTrigger_t> s;
      m_enteringTriggerQueue[it->measId] = s;
      m_leavingTriggerQueue[it->measId] = s;
    }

  if (mc.haveMeasGapConfig)
    {
      NS_FATAL_ERROR ("measurement gaps are currently not supported");
    }

  if (mc.haveSmeasure)
    {
      NS_FATAL_ERROR ("s-measure is currently not supported");
    }

  if (mc.haveSpeedStatePars)
    {
      NS_FATAL_ERROR ("SpeedStatePars are currently not supported");
    }
}

void
LteUeRrc::SaveUeMeasurements (uint16_t cellId, double rsrp, double rsrq,
                              bool useLayer3Filtering)
{
  NS_LOG_FUNCTION (this << cellId << rsrp << rsrq << useLayer3Filtering);

  std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedMeasValues.find (cellId);

  if (storedMeasIt != m_storedMeasValues.end ())
    {
      if (useLayer3Filtering)
        {
          // F_n = (1-a) F_{n-1} + a M_n
          storedMeasIt->second.rsrp = (1 - m_varMeasConfig.aRsrp) * storedMeasIt->second.rsrp
            + m_varMeasConfig.aRsrp * rsrp;

          if (std::isnan (storedMeasIt->second.rsrq))
            {
              // the previous RSRQ measurements provided UE PHY are invalid
              storedMeasIt->second.rsrq = rsrq; // replace it with unfiltered value
            }
          else
            {
              storedMeasIt->second.rsrq = (1 - m_varMeasConfig.aRsrq) * storedMeasIt->second.rsrq
                + m_varMeasConfig.aRsrq * rsrq;
            }
        }
      else
        {
          storedMeasIt->second.rsrp = rsrp;
          storedMeasIt->second.rsrq = rsrq;
        }
    }
  else
    {
      // first value is always unfiltered
      MeasValues v;
      v.rsrp = rsrp;
      v.rsrq = rsrq;
      std::pair<uint16_t, MeasValues> val (cellId, v);
      std::pair<std::map<uint16_t, MeasValues>::iterator, bool>
        ret = m_storedMeasValues.insert (val);
      NS_ASSERT_MSG (ret.second == true, "element already existed");
      storedMeasIt = ret.first;
    }

  NS_LOG_DEBUG (this << " IMSI " << m_imsi << " state " << ToString (m_state)
                     << ", measured cell " << m_cellId
                     << ", new RSRP " << rsrp << " stored " << storedMeasIt->second.rsrp
                     << ", new RSRQ " << rsrq << " stored " << storedMeasIt->second.rsrq);
  storedMeasIt->second.timestamp = Simulator::Now ();

} // end of void SaveUeMeasurements

void
LteUeRrc::MeasurementReportTriggering (uint8_t measId)
{
  NS_LOG_FUNCTION (this << (uint16_t) measId);

  std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator measIdIt =
    m_varMeasConfig.measIdList.find (measId);
  NS_ASSERT (measIdIt != m_varMeasConfig.measIdList.end ());
  NS_ASSERT (measIdIt->first == measIdIt->second.measId);

  std::map<uint8_t, LteRrcSap::ReportConfigToAddMod>::iterator
    reportConfigIt = m_varMeasConfig.reportConfigList.find (measIdIt->second.reportConfigId);
  NS_ASSERT (reportConfigIt != m_varMeasConfig.reportConfigList.end ());
  LteRrcSap::ReportConfigEutra& reportConfigEutra = reportConfigIt->second.reportConfigEutra;

  std::map<uint8_t, LteRrcSap::MeasObjectToAddMod>::iterator
    measObjectIt = m_varMeasConfig.measObjectList.find (measIdIt->second.measObjectId);
  NS_ASSERT (measObjectIt != m_varMeasConfig.measObjectList.end ());
  LteRrcSap::MeasObjectEutra& measObjectEutra = measObjectIt->second.measObjectEutra;

  std::map<uint8_t, VarMeasReport>::iterator
    measReportIt = m_varMeasReportList.find (measId);
  bool isMeasIdInReportList = (measReportIt != m_varMeasReportList.end ());

  // we don't check the purpose field, as it is only included for
  // triggerType == periodical, which is not supported
  NS_ASSERT_MSG (reportConfigEutra.triggerType
                 == LteRrcSap::ReportConfigEutra::EVENT,
                 "only triggerType == event is supported");
  // only EUTRA is supported, no need to check for it

  NS_LOG_LOGIC (this << " considering measId " << (uint32_t) measId);
  bool eventEntryCondApplicable = false;
  bool eventLeavingCondApplicable = false;
  ConcernedCells_t concernedCellsEntry;
  ConcernedCells_t concernedCellsLeaving;

  switch (reportConfigEutra.eventId)
    {
    case LteRrcSap::ReportConfigEutra::EVENT_A1:
      {
        /*
         * Event A1 (Serving becomes better than threshold)
         * Please refer to 3GPP TS 36.331 Section 5.5.4.2
         */

        double ms; // Ms, the measurement result of the serving cell
        double thresh; // Thresh, the threshold parameter for this event
        // Hys, the hysteresis parameter for this event.
        double hys = EutranMeasurementMapping::IeValue2ActualHysteresis (reportConfigEutra.hysteresis);

        switch (reportConfigEutra.triggerQuantity)
          {
          case LteRrcSap::ReportConfigEutra::RSRP:
            ms = m_storedMeasValues[m_cellId].rsrp;
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRP);
            thresh = EutranMeasurementMapping::RsrpRange2Dbm (reportConfigEutra.threshold1.range);
            break;
          case LteRrcSap::ReportConfigEutra::RSRQ:
            ms = m_storedMeasValues[m_cellId].rsrq;
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRQ);
            thresh = EutranMeasurementMapping::RsrqRange2Db (reportConfigEutra.threshold1.range);
            break;
          default:
            NS_FATAL_ERROR ("unsupported triggerQuantity");
            break;
          }

        // Inequality A1-1 (Entering condition): Ms - Hys > Thresh
        bool entryCond = ms - hys > thresh;

        if (entryCond)
          {
            if (!isMeasIdInReportList)
              {
                concernedCellsEntry.push_back (m_cellId);
                eventEntryCondApplicable = true;
              }
            else
              {
                /*
                 * This is to check that the triggered cell recorded in the
                 * VarMeasReportList is the serving cell.
                 */
                NS_ASSERT (measReportIt->second.cellsTriggeredList.find (m_cellId)
                           != measReportIt->second.cellsTriggeredList.end ());
              }
          }
        else if (reportConfigEutra.timeToTrigger > 0)
          {
            CancelEnteringTrigger (measId);
          }

        // Inequality A1-2 (Leaving condition): Ms + Hys < Thresh
        bool leavingCond = ms + hys < thresh;

        if (leavingCond)
          {
            if (isMeasIdInReportList)
              {
                /*
                 * This is to check that the triggered cell recorded in the
                 * VarMeasReportList is the serving cell.
                 */
                NS_ASSERT (measReportIt->second.cellsTriggeredList.find (m_cellId)
                           != measReportIt->second.cellsTriggeredList.end ());
                concernedCellsLeaving.push_back (m_cellId);
                eventLeavingCondApplicable = true;
              }
          }
        else if (reportConfigEutra.timeToTrigger > 0)
          {
            CancelLeavingTrigger (measId);
          }

        NS_LOG_LOGIC (this << " event A1: serving cell " << m_cellId
                           << " ms=" << ms << " thresh=" << thresh
                           << " entryCond=" << entryCond
                           << " leavingCond=" << leavingCond);

      } // end of case LteRrcSap::ReportConfigEutra::EVENT_A1

      break;

    case LteRrcSap::ReportConfigEutra::EVENT_A2:
      {
        /*
         * Event A2 (Serving becomes worse than threshold)
         * Please refer to 3GPP TS 36.331 Section 5.5.4.3
         */

        double ms; // Ms, the measurement result of the serving cell
        double thresh; // Thresh, the threshold parameter for this event
        // Hys, the hysteresis parameter for this event.
        double hys = EutranMeasurementMapping::IeValue2ActualHysteresis (reportConfigEutra.hysteresis);

        switch (reportConfigEutra.triggerQuantity)
          {
          case LteRrcSap::ReportConfigEutra::RSRP:
            ms = m_storedMeasValues[m_cellId].rsrp;
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRP);
            thresh = EutranMeasurementMapping::RsrpRange2Dbm (reportConfigEutra.threshold1.range);
            break;
          case LteRrcSap::ReportConfigEutra::RSRQ:
            ms = m_storedMeasValues[m_cellId].rsrq;
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRQ);
            thresh = EutranMeasurementMapping::RsrqRange2Db (reportConfigEutra.threshold1.range);
            break;
          default:
            NS_FATAL_ERROR ("unsupported triggerQuantity");
            break;
          }

        // Inequality A2-1 (Entering condition): Ms + Hys < Thresh
        bool entryCond = ms + hys < thresh;

        if (entryCond)
          {
            if (!isMeasIdInReportList)
              {
                concernedCellsEntry.push_back (m_cellId);
                eventEntryCondApplicable = true;
              }
            else
              {
                /*
                 * This is to check that the triggered cell recorded in the
                 * VarMeasReportList is the serving cell.
                 */
                NS_ASSERT (measReportIt->second.cellsTriggeredList.find (m_cellId)
                           != measReportIt->second.cellsTriggeredList.end ());
              }
          }
        else if (reportConfigEutra.timeToTrigger > 0)
          {
            CancelEnteringTrigger (measId);
          }

        // Inequality A2-2 (Leaving condition): Ms - Hys > Thresh
        bool leavingCond = ms - hys > thresh;

        if (leavingCond)
          {
            if (isMeasIdInReportList)
              {
                /*
                 * This is to check that the triggered cell recorded in the
                 * VarMeasReportList is the serving cell.
                 */
                NS_ASSERT (measReportIt->second.cellsTriggeredList.find (m_cellId)
                           != measReportIt->second.cellsTriggeredList.end ());
                concernedCellsLeaving.push_back (m_cellId);
                eventLeavingCondApplicable = true;
              }
          }
        else if (reportConfigEutra.timeToTrigger > 0)
          {
            CancelLeavingTrigger (measId);
          }

        NS_LOG_LOGIC (this << " event A2: serving cell " << m_cellId
                           << " ms=" << ms << " thresh=" << thresh
                           << " entryCond=" << entryCond
                           << " leavingCond=" << leavingCond);

      } // end of case LteRrcSap::ReportConfigEutra::EVENT_A2

      break;

    case LteRrcSap::ReportConfigEutra::EVENT_A3:
      {
        /*
         * Event A3 (Neighbour becomes offset better than PCell)
         * Please refer to 3GPP TS 36.331 Section 5.5.4.4
         */

        double mn; // Mn, the measurement result of the neighbouring cell
        double ofn = measObjectEutra.offsetFreq; // Ofn, the frequency specific offset of the frequency of the
        double ocn = 0.0; // Ocn, the cell specific offset of the neighbour cell
        double mp; // Mp, the measurement result of the PCell
        double ofp = measObjectEutra.offsetFreq; // Ofp, the frequency specific offset of the primary frequency
        double ocp = 0.0; // Ocp, the cell specific offset of the PCell
        // Off, the offset parameter for this event.
        double off = EutranMeasurementMapping::IeValue2ActualA3Offset (reportConfigEutra.a3Offset);
        // Hys, the hysteresis parameter for this event.
        double hys = EutranMeasurementMapping::IeValue2ActualHysteresis (reportConfigEutra.hysteresis);

        switch (reportConfigEutra.triggerQuantity)
          {
          case LteRrcSap::ReportConfigEutra::RSRP:
            mp = m_storedMeasValues[m_cellId].rsrp;
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRP);
            break;
          case LteRrcSap::ReportConfigEutra::RSRQ:
            mp = m_storedMeasValues[m_cellId].rsrq;
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRQ);
            break;
          default:
            NS_FATAL_ERROR ("unsupported triggerQuantity");
            break;
          }

        for (std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedMeasValues.begin ();
             storedMeasIt != m_storedMeasValues.end ();
             ++storedMeasIt)
          {
            uint16_t cellId = storedMeasIt->first;
            if (cellId == m_cellId)
              {
                continue;
              }

            switch (reportConfigEutra.triggerQuantity)
              {
              case LteRrcSap::ReportConfigEutra::RSRP:
                mn = storedMeasIt->second.rsrp;
                break;
              case LteRrcSap::ReportConfigEutra::RSRQ:
                mn = storedMeasIt->second.rsrq;
                break;
              default:
                NS_FATAL_ERROR ("unsupported triggerQuantity");
                break;
              }

            bool hasTriggered = isMeasIdInReportList
              && (measReportIt->second.cellsTriggeredList.find (cellId)
                  != measReportIt->second.cellsTriggeredList.end ());

            // Inequality A3-1 (Entering condition): Mn + Ofn + Ocn - Hys > Mp + Ofp + Ocp + Off
            bool entryCond = mn + ofn + ocn - hys > mp + ofp + ocp + off;

            if (entryCond)
              {
                if (!hasTriggered)
                  {
                    concernedCellsEntry.push_back (cellId);
                    eventEntryCondApplicable = true;
                  }
              }
            else if (reportConfigEutra.timeToTrigger > 0)
              {
                CancelEnteringTrigger (measId, cellId);
              }

            // Inequality A3-2 (Leaving condition): Mn + Ofn + Ocn + Hys < Mp + Ofp + Ocp + Off
            bool leavingCond = mn + ofn + ocn + hys < mp + ofp + ocp + off;

            if (leavingCond)
              {
                if (hasTriggered)
                  {
                    concernedCellsLeaving.push_back (cellId);
                    eventLeavingCondApplicable = true;
                  }
              }
            else if (reportConfigEutra.timeToTrigger > 0)
              {
                CancelLeavingTrigger (measId, cellId);
              }

            NS_LOG_LOGIC (this << " event A3: neighbor cell " << cellId
                               << " mn=" << mn << " mp=" << mp << " offset=" << off
                               << " entryCond=" << entryCond
                               << " leavingCond=" << leavingCond);

          } // end of for (storedMeasIt)

      } // end of case LteRrcSap::ReportConfigEutra::EVENT_A3

      break;

    case LteRrcSap::ReportConfigEutra::EVENT_A4:
      {
        /*
         * Event A4 (Neighbour becomes better than threshold)
         * Please refer to 3GPP TS 36.331 Section 5.5.4.5
         */

        double mn; // Mn, the measurement result of the neighbouring cell
        double ofn = measObjectEutra.offsetFreq; // Ofn, the frequency specific offset of the frequency of the
        double ocn = 0.0; // Ocn, the cell specific offset of the neighbour cell
        double thresh; // Thresh, the threshold parameter for this event
        // Hys, the hysteresis parameter for this event.
        double hys = EutranMeasurementMapping::IeValue2ActualHysteresis (reportConfigEutra.hysteresis);

        switch (reportConfigEutra.triggerQuantity)
          {
          case LteRrcSap::ReportConfigEutra::RSRP:
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRP);
            thresh = EutranMeasurementMapping::RsrpRange2Dbm (reportConfigEutra.threshold1.range);
            break;
          case LteRrcSap::ReportConfigEutra::RSRQ:
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRQ);
            thresh = EutranMeasurementMapping::RsrqRange2Db (reportConfigEutra.threshold1.range);
            break;
          default:
            NS_FATAL_ERROR ("unsupported triggerQuantity");
            break;
          }

        for (std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedMeasValues.begin ();
             storedMeasIt != m_storedMeasValues.end ();
             ++storedMeasIt)
          {
            uint16_t cellId = storedMeasIt->first;
            if (cellId == m_cellId)
              {
                continue;
              }

            switch (reportConfigEutra.triggerQuantity)
              {
              case LteRrcSap::ReportConfigEutra::RSRP:
                mn = storedMeasIt->second.rsrp;
                break;
              case LteRrcSap::ReportConfigEutra::RSRQ:
                mn = storedMeasIt->second.rsrq;
                break;
              default:
                NS_FATAL_ERROR ("unsupported triggerQuantity");
                break;
              }

            bool hasTriggered = isMeasIdInReportList
              && (measReportIt->second.cellsTriggeredList.find (cellId)
                  != measReportIt->second.cellsTriggeredList.end ());

            // Inequality A4-1 (Entering condition): Mn + Ofn + Ocn - Hys > Thresh
            bool entryCond = mn + ofn + ocn - hys > thresh;

            if (entryCond)
              {
                if (!hasTriggered)
                  {
                    concernedCellsEntry.push_back (cellId);
                    eventEntryCondApplicable = true;
                  }
              }
            else if (reportConfigEutra.timeToTrigger > 0)
              {
                CancelEnteringTrigger (measId, cellId);
              }

            // Inequality A4-2 (Leaving condition): Mn + Ofn + Ocn + Hys < Thresh
            bool leavingCond = mn + ofn + ocn + hys < thresh;

            if (leavingCond)
              {
                if (hasTriggered)
                  {
                    concernedCellsLeaving.push_back (cellId);
                    eventLeavingCondApplicable = true;
                  }
              }
            else if (reportConfigEutra.timeToTrigger > 0)
              {
                CancelLeavingTrigger (measId, cellId);
              }

            NS_LOG_LOGIC (this << " event A4: neighbor cell " << cellId
                               << " mn=" << mn << " thresh=" << thresh
                               << " entryCond=" << entryCond
                               << " leavingCond=" << leavingCond);

          } // end of for (storedMeasIt)

      } // end of case LteRrcSap::ReportConfigEutra::EVENT_A4

      break;

    case LteRrcSap::ReportConfigEutra::EVENT_A5:
      {
        /*
         * Event A5 (PCell becomes worse than threshold1 and neighbour
         * becomes better than threshold2)
         * Please refer to 3GPP TS 36.331 Section 5.5.4.6
         */

        double mp; // Mp, the measurement result of the PCell
        double mn; // Mn, the measurement result of the neighbouring cell
        double ofn = measObjectEutra.offsetFreq; // Ofn, the frequency specific offset of the frequency of the
        double ocn = 0.0; // Ocn, the cell specific offset of the neighbour cell
        double thresh1; // Thresh1, the threshold parameter for this event
        double thresh2; // Thresh2, the threshold parameter for this event
        // Hys, the hysteresis parameter for this event.
        double hys = EutranMeasurementMapping::IeValue2ActualHysteresis (reportConfigEutra.hysteresis);

        switch (reportConfigEutra.triggerQuantity)
          {
          case LteRrcSap::ReportConfigEutra::RSRP:
            mp = m_storedMeasValues[m_cellId].rsrp;
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRP);
            NS_ASSERT (reportConfigEutra.threshold2.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRP);
            thresh1 = EutranMeasurementMapping::RsrpRange2Dbm (reportConfigEutra.threshold1.range);
            thresh2 = EutranMeasurementMapping::RsrpRange2Dbm (reportConfigEutra.threshold2.range);
            break;
          case LteRrcSap::ReportConfigEutra::RSRQ:
            mp = m_storedMeasValues[m_cellId].rsrq;
            NS_ASSERT (reportConfigEutra.threshold1.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRQ);
            NS_ASSERT (reportConfigEutra.threshold2.choice
                       == LteRrcSap::ThresholdEutra::THRESHOLD_RSRQ);
            thresh1 = EutranMeasurementMapping::RsrqRange2Db (reportConfigEutra.threshold1.range);
            thresh2 = EutranMeasurementMapping::RsrqRange2Db (reportConfigEutra.threshold2.range);
            break;
          default:
            NS_FATAL_ERROR ("unsupported triggerQuantity");
            break;
          }

        // Inequality A5-1 (Entering condition 1): Mp + Hys < Thresh1
        bool entryCond = mp + hys < thresh1;

        if (entryCond)
          {
            for (std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedMeasValues.begin ();
                 storedMeasIt != m_storedMeasValues.end ();
                 ++storedMeasIt)
              {
                uint16_t cellId = storedMeasIt->first;
                if (cellId == m_cellId)
                  {
                    continue;
                  }

                switch (reportConfigEutra.triggerQuantity)
                  {
                  case LteRrcSap::ReportConfigEutra::RSRP:
                    mn = storedMeasIt->second.rsrp;
                    break;
                  case LteRrcSap::ReportConfigEutra::RSRQ:
                    mn = storedMeasIt->second.rsrq;
                    break;
                  default:
                    NS_FATAL_ERROR ("unsupported triggerQuantity");
                    break;
                  }

                bool hasTriggered = isMeasIdInReportList
                  && (measReportIt->second.cellsTriggeredList.find (cellId)
                      != measReportIt->second.cellsTriggeredList.end ());

                // Inequality A5-2 (Entering condition 2): Mn + Ofn + Ocn - Hys > Thresh2

                entryCond = mn + ofn + ocn - hys > thresh2;

                if (entryCond)
                  {
                    if (!hasTriggered)
                      {
                        concernedCellsEntry.push_back (cellId);
                        eventEntryCondApplicable = true;
                      }
                  }
                else if (reportConfigEutra.timeToTrigger > 0)
                  {
                    CancelEnteringTrigger (measId, cellId);
                  }

                NS_LOG_LOGIC (this << " event A5: neighbor cell " << cellId
                                   << " mn=" << mn << " mp=" << mp
                                   << " thresh2=" << thresh2
                                   << " thresh1=" << thresh1
                                   << " entryCond=" << entryCond);

              } // end of for (storedMeasIt)

          } // end of if (entryCond)
        else
          {
            NS_LOG_LOGIC (this << " event A5: serving cell " << m_cellId
                               << " mp=" << mp << " thresh1=" << thresh1
                               << " entryCond=" << entryCond);

            if (reportConfigEutra.timeToTrigger > 0)
              {
                CancelEnteringTrigger (measId);
              }
          }

        if (isMeasIdInReportList)
          {
            // Inequality A5-3 (Leaving condition 1): Mp - Hys > Thresh1
            bool leavingCond = mp - hys > thresh1;

            if (leavingCond)
              {
                if (reportConfigEutra.timeToTrigger == 0)
                  {
                    // leaving condition #2 does not have to be checked

                    for (std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedMeasValues.begin ();
                         storedMeasIt != m_storedMeasValues.end ();
                         ++storedMeasIt)
                      {
                        uint16_t cellId = storedMeasIt->first;
                        if (cellId == m_cellId)
                          {
                            continue;
                          }

                        if (measReportIt->second.cellsTriggeredList.find (cellId)
                            != measReportIt->second.cellsTriggeredList.end ())
                          {
                            concernedCellsLeaving.push_back (cellId);
                            eventLeavingCondApplicable = true;
                          }
                      }
                  } // end of if (reportConfigEutra.timeToTrigger == 0)
                else
                  {
                    // leaving condition #2 has to be checked to cancel time-to-trigger

                    for (std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedMeasValues.begin ();
                         storedMeasIt != m_storedMeasValues.end ();
                         ++storedMeasIt)
                      {
                        uint16_t cellId = storedMeasIt->first;
                        if (cellId == m_cellId)
                          {
                            continue;
                          }

                        if (measReportIt->second.cellsTriggeredList.find (cellId)
                            != measReportIt->second.cellsTriggeredList.end ())
                          {
                            switch (reportConfigEutra.triggerQuantity)
                              {
                              case LteRrcSap::ReportConfigEutra::RSRP:
                                mn = storedMeasIt->second.rsrp;
                                break;
                              case LteRrcSap::ReportConfigEutra::RSRQ:
                                mn = storedMeasIt->second.rsrq;
                                break;
                              default:
                                NS_FATAL_ERROR ("unsupported triggerQuantity");
                                break;
                              }

                            // Inequality A5-4 (Leaving condition 2): Mn + Ofn + Ocn + Hys < Thresh2

                            leavingCond = mn + ofn + ocn + hys < thresh2;

                            if (!leavingCond)
                              {
                                CancelLeavingTrigger (measId, cellId);
                              }

                            /*
                             * Whatever the result of leaving condition #2, this
                             * cell is still "in", because leaving condition #1
                             * is already true.
                             */
                            concernedCellsLeaving.push_back (cellId);
                            eventLeavingCondApplicable = true;

                            NS_LOG_LOGIC (this << " event A5: neighbor cell " << cellId
                                               << " mn=" << mn << " mp=" << mp
                                               << " thresh2=" << thresh2
                                               << " thresh1=" << thresh1
                                               << " leavingCond=" << leavingCond);

                          } // end of if (measReportIt->second.cellsTriggeredList.find (cellId)
                            //            != measReportIt->second.cellsTriggeredList.end ())

                      } // end of for (storedMeasIt)

                  } // end of else of if (reportConfigEutra.timeToTrigger == 0)

                NS_LOG_LOGIC (this << " event A5: serving cell " << m_cellId
                                   << " mp=" << mp << " thresh1=" << thresh1
                                   << " leavingCond=" << leavingCond);

              } // end of if (leavingCond)
            else
              {
                if (reportConfigEutra.timeToTrigger > 0)
                  {
                    CancelLeavingTrigger (measId);
                  }

                // check leaving condition #2

                for (std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedMeasValues.begin ();
                     storedMeasIt != m_storedMeasValues.end ();
                     ++storedMeasIt)
                  {
                    uint16_t cellId = storedMeasIt->first;
                    if (cellId == m_cellId)
                      {
                        continue;
                      }

                    if (measReportIt->second.cellsTriggeredList.find (cellId)
                        != measReportIt->second.cellsTriggeredList.end ())
                      {
                        switch (reportConfigEutra.triggerQuantity)
                          {
                          case LteRrcSap::ReportConfigEutra::RSRP:
                            mn = storedMeasIt->second.rsrp;
                            break;
                          case LteRrcSap::ReportConfigEutra::RSRQ:
                            mn = storedMeasIt->second.rsrq;
                            break;
                          default:
                            NS_FATAL_ERROR ("unsupported triggerQuantity");
                            break;
                          }

                        // Inequality A5-4 (Leaving condition 2): Mn + Ofn + Ocn + Hys < Thresh2
                        leavingCond = mn + ofn + ocn + hys < thresh2;

                        if (leavingCond)
                          {
                            concernedCellsLeaving.push_back (cellId);
                            eventLeavingCondApplicable = true;
                          }

                        NS_LOG_LOGIC (this << " event A5: neighbor cell " << cellId
                                           << " mn=" << mn << " mp=" << mp
                                           << " thresh2=" << thresh2
                                           << " thresh1=" << thresh1
                                           << " leavingCond=" << leavingCond);

                      } // end of if (measReportIt->second.cellsTriggeredList.find (cellId)
                        //            != measReportIt->second.cellsTriggeredList.end ())

                  } // end of for (storedMeasIt)

              } // end of else of if (leavingCond)

          } // end of if (isMeasIdInReportList)

      } // end of case LteRrcSap::ReportConfigEutra::EVENT_A5

      break;

    default:
      NS_FATAL_ERROR ("unsupported eventId " << reportConfigEutra.eventId);
      break;

    } // switch (event type)

  NS_LOG_LOGIC (this << " eventEntryCondApplicable=" << eventEntryCondApplicable
                     << " eventLeavingCondApplicable=" << eventLeavingCondApplicable);

  if (eventEntryCondApplicable)
    {
      if (reportConfigEutra.timeToTrigger == 0)
        {
          VarMeasReportListAdd (measId, concernedCellsEntry);
        }
      else
        {
          PendingTrigger_t t;
          t.measId = measId;
          t.concernedCells = concernedCellsEntry;
          t.timer = Simulator::Schedule (MilliSeconds (reportConfigEutra.timeToTrigger),
                                         &LteUeRrc::VarMeasReportListAdd, this,
                                         measId, concernedCellsEntry);
          std::map<uint8_t, std::list<PendingTrigger_t> >::iterator
            enteringTriggerIt = m_enteringTriggerQueue.find (measId);
          NS_ASSERT (enteringTriggerIt != m_enteringTriggerQueue.end ());
          enteringTriggerIt->second.push_back (t);
        }
    }

  if (eventLeavingCondApplicable)
    {
      // reportOnLeave will only be set when eventId = eventA3
      bool reportOnLeave = (reportConfigEutra.eventId == LteRrcSap::ReportConfigEutra::EVENT_A3)
        && reportConfigEutra.reportOnLeave;

      if (reportConfigEutra.timeToTrigger == 0)
        {
          VarMeasReportListErase (measId, concernedCellsLeaving, reportOnLeave);
        }
      else
        {
          PendingTrigger_t t;
          t.measId = measId;
          t.concernedCells = concernedCellsLeaving;
          t.timer = Simulator::Schedule (MilliSeconds (reportConfigEutra.timeToTrigger),
                                         &LteUeRrc::VarMeasReportListErase, this,
                                         measId, concernedCellsLeaving, reportOnLeave);
          std::map<uint8_t, std::list<PendingTrigger_t> >::iterator
            leavingTriggerIt = m_leavingTriggerQueue.find (measId);
          NS_ASSERT (leavingTriggerIt != m_leavingTriggerQueue.end ());
          leavingTriggerIt->second.push_back (t);
        }
    }

} // end of void LteUeRrc::MeasurementReportTriggering (uint8_t measId)

void
LteUeRrc::CancelEnteringTrigger (uint8_t measId)
{
  NS_LOG_FUNCTION (this << (uint16_t) measId);

  std::map<uint8_t, std::list<PendingTrigger_t> >::iterator
    it1 = m_enteringTriggerQueue.find (measId);
  NS_ASSERT (it1 != m_enteringTriggerQueue.end ());

  if (!it1->second.empty ())
    {
      std::list<PendingTrigger_t>::iterator it2;
      for (it2 = it1->second.begin (); it2 != it1->second.end (); ++it2)
        {
          NS_ASSERT (it2->measId == measId);
          NS_LOG_LOGIC (this << " canceling entering time-to-trigger event at "
                             << Simulator::GetDelayLeft (it2->timer).GetSeconds ());
          Simulator::Cancel (it2->timer);
        }

      it1->second.clear ();
    }
}

void
LteUeRrc::CancelEnteringTrigger (uint8_t measId, uint16_t cellId)
{
  NS_LOG_FUNCTION (this << (uint16_t) measId << cellId);

  std::map<uint8_t, std::list<PendingTrigger_t> >::iterator
    it1 = m_enteringTriggerQueue.find (measId);
  NS_ASSERT (it1 != m_enteringTriggerQueue.end ());

  std::list<PendingTrigger_t>::iterator it2 = it1->second.begin ();
  while (it2 != it1->second.end ())
    {
      NS_ASSERT (it2->measId == measId);

      ConcernedCells_t::iterator it3;
      for (it3 = it2->concernedCells.begin ();
           it3 != it2->concernedCells.end (); ++it3)
        {
          if (*it3 == cellId)
            {
              it3 = it2->concernedCells.erase (it3);
            }
        }

      if (it2->concernedCells.empty ())
        {
          NS_LOG_LOGIC (this << " canceling entering time-to-trigger event at "
                             << Simulator::GetDelayLeft (it2->timer).GetSeconds ());
          Simulator::Cancel (it2->timer);
          it2 = it1->second.erase (it2);
        }
      else
        {
          it2++;
        }
    }
}

void
LteUeRrc::CancelLeavingTrigger (uint8_t measId)
{
  NS_LOG_FUNCTION (this << (uint16_t) measId);

  std::map<uint8_t, std::list<PendingTrigger_t> >::iterator
    it1 = m_leavingTriggerQueue.find (measId);
  NS_ASSERT (it1 != m_leavingTriggerQueue.end ());

  if (!it1->second.empty ())
    {
      std::list<PendingTrigger_t>::iterator it2;
      for (it2 = it1->second.begin (); it2 != it1->second.end (); ++it2)
        {
          NS_ASSERT (it2->measId == measId);
          NS_LOG_LOGIC (this << " canceling leaving time-to-trigger event at "
                             << Simulator::GetDelayLeft (it2->timer).GetSeconds ());
          Simulator::Cancel (it2->timer);
        }

      it1->second.clear ();
    }
}

void
LteUeRrc::CancelLeavingTrigger (uint8_t measId, uint16_t cellId)
{
  NS_LOG_FUNCTION (this << (uint16_t) measId << cellId);

  std::map<uint8_t, std::list<PendingTrigger_t> >::iterator
    it1 = m_leavingTriggerQueue.find (measId);
  NS_ASSERT (it1 != m_leavingTriggerQueue.end ());

  std::list<PendingTrigger_t>::iterator it2 = it1->second.begin ();
  while (it2 != it1->second.end ())
    {
      NS_ASSERT (it2->measId == measId);

      ConcernedCells_t::iterator it3;
      for (it3 = it2->concernedCells.begin ();
           it3 != it2->concernedCells.end (); ++it3)
        {
          if (*it3 == cellId)
            {
              it3 = it2->concernedCells.erase (it3);
            }
        }

      if (it2->concernedCells.empty ())
        {
          NS_LOG_LOGIC (this << " canceling leaving time-to-trigger event at "
                             << Simulator::GetDelayLeft (it2->timer).GetSeconds ());
          Simulator::Cancel (it2->timer);
          it2 = it1->second.erase (it2);
        }
      else
        {
          it2++;
        }
    }
}

void
LteUeRrc::VarMeasReportListAdd (uint8_t measId, ConcernedCells_t enteringCells)
{
  NS_LOG_FUNCTION (this << (uint16_t) measId);
  NS_ASSERT (!enteringCells.empty ());

  std::map<uint8_t, VarMeasReport>::iterator
    measReportIt = m_varMeasReportList.find (measId);

  if (measReportIt == m_varMeasReportList.end ())
    {
      VarMeasReport r;
      r.measId = measId;
      std::pair<uint8_t, VarMeasReport> val (measId, r);
      std::pair<std::map<uint8_t, VarMeasReport>::iterator, bool>
        ret = m_varMeasReportList.insert (val);
      NS_ASSERT_MSG (ret.second == true, "element already existed");
      measReportIt = ret.first;
    }

  NS_ASSERT (measReportIt != m_varMeasReportList.end ());

  for (ConcernedCells_t::const_iterator it = enteringCells.begin ();
       it != enteringCells.end ();
       ++it)
    {
      measReportIt->second.cellsTriggeredList.insert (*it);
    }

  NS_ASSERT (!measReportIt->second.cellsTriggeredList.empty ());

  // #issue 224, schedule only when there is no periodic event scheduled already
  if (!measReportIt->second.periodicReportTimer.IsPending ())
    {
      measReportIt->second.numberOfReportsSent = 0;
      measReportIt->second.periodicReportTimer
        = Simulator::Schedule (UE_MEASUREMENT_REPORT_DELAY,
                               &LteUeRrc::SendMeasurementReport,
                               this, measId);
    }

  std::map<uint8_t, std::list<PendingTrigger_t> >::iterator
    enteringTriggerIt = m_enteringTriggerQueue.find (measId);
  NS_ASSERT (enteringTriggerIt != m_enteringTriggerQueue.end ());
  if (!enteringTriggerIt->second.empty ())
    {
      /*
       * Assumptions at this point:
       *  - the call to this function was delayed by time-to-trigger;
       *  - the time-to-trigger delay is fixed (not adaptive/dynamic); and
       *  - the first element in the list is associated with this function call.
       */
      enteringTriggerIt->second.pop_front ();

      if (!enteringTriggerIt->second.empty ())
        {
          /*
           * To prevent the same set of cells triggering again in the future,
           * we clean up the time-to-trigger queue. This case might occur when
           * time-to-trigger > 200 ms.
           */
          for (ConcernedCells_t::const_iterator it = enteringCells.begin ();
               it != enteringCells.end (); ++it)
            {
              CancelEnteringTrigger (measId, *it);
            }
        }

    } // end of if (!enteringTriggerIt->second.empty ())

} // end of LteUeRrc::VarMeasReportListAdd

void
LteUeRrc::VarMeasReportListErase (uint8_t measId, ConcernedCells_t leavingCells,
                                  bool reportOnLeave)
{
  NS_LOG_FUNCTION (this << (uint16_t) measId);
  NS_ASSERT (!leavingCells.empty ());

  std::map<uint8_t, VarMeasReport>::iterator
    measReportIt = m_varMeasReportList.find (measId);
  NS_ASSERT (measReportIt != m_varMeasReportList.end ());

  for (ConcernedCells_t::const_iterator it = leavingCells.begin ();
       it != leavingCells.end ();
       ++it)
    {
      measReportIt->second.cellsTriggeredList.erase (*it);
    }

  if (reportOnLeave)
    {
      // runs immediately without UE_MEASUREMENT_REPORT_DELAY
      SendMeasurementReport (measId);
    }

  if (measReportIt->second.cellsTriggeredList.empty ())
    {
      measReportIt->second.periodicReportTimer.Cancel ();
      m_varMeasReportList.erase (measReportIt);
    }

  std::map<uint8_t, std::list<PendingTrigger_t> >::iterator
    leavingTriggerIt = m_leavingTriggerQueue.find (measId);
  NS_ASSERT (leavingTriggerIt != m_leavingTriggerQueue.end ());
  if (!leavingTriggerIt->second.empty ())
    {
      /*
       * Assumptions at this point:
       *  - the call to this function was delayed by time-to-trigger; and
       *  - the time-to-trigger delay is fixed (not adaptive/dynamic); and
       *  - the first element in the list is associated with this function call.
       */
      leavingTriggerIt->second.pop_front ();

      if (!leavingTriggerIt->second.empty ())
        {
          /*
           * To prevent the same set of cells triggering again in the future,
           * we clean up the time-to-trigger queue. This case might occur when
           * time-to-trigger > 200 ms.
           */
          for (ConcernedCells_t::const_iterator it = leavingCells.begin ();
               it != leavingCells.end (); ++it)
            {
              CancelLeavingTrigger (measId, *it);
            }
        }

    } // end of if (!leavingTriggerIt->second.empty ())

} // end of LteUeRrc::VarMeasReportListErase

void
LteUeRrc::VarMeasReportListClear (uint8_t measId)
{
  NS_LOG_FUNCTION (this << (uint16_t) measId);

  // remove the measurement reporting entry for this measId from the VarMeasReportList
  std::map<uint8_t, VarMeasReport>::iterator
    measReportIt = m_varMeasReportList.find (measId);
  if (measReportIt != m_varMeasReportList.end ())
    {
      NS_LOG_LOGIC (this << " deleting existing report for measId " << (uint16_t) measId);
      measReportIt->second.periodicReportTimer.Cancel ();
      m_varMeasReportList.erase (measReportIt);
    }

  CancelEnteringTrigger (measId);
  CancelLeavingTrigger (measId);
}

void 
LteUeRrc::SendMeasurementReport (uint8_t measId)
{
  NS_LOG_FUNCTION (this << (uint16_t) measId);
  //  3GPP TS 36.331 section 5.5.5 Measurement reporting

  std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator 
    measIdIt = m_varMeasConfig.measIdList.find (measId);
  NS_ASSERT (measIdIt != m_varMeasConfig.measIdList.end ());

  std::map<uint8_t, LteRrcSap::ReportConfigToAddMod>::iterator 
    reportConfigIt = m_varMeasConfig.reportConfigList.find (measIdIt->second.reportConfigId);
  NS_ASSERT (reportConfigIt != m_varMeasConfig.reportConfigList.end ());
  LteRrcSap::ReportConfigEutra& reportConfigEutra = reportConfigIt->second.reportConfigEutra;

  LteRrcSap::MeasurementReport measurementReport;
  LteRrcSap::MeasResults& measResults = measurementReport.measResults;
  measResults.measId = measId;

  std::map<uint16_t, MeasValues>::iterator servingMeasIt = m_storedMeasValues.find (m_cellId);
  NS_ASSERT (servingMeasIt != m_storedMeasValues.end ());
  measResults.rsrpResult = EutranMeasurementMapping::Dbm2RsrpRange (servingMeasIt->second.rsrp);
  measResults.rsrqResult = EutranMeasurementMapping::Db2RsrqRange (servingMeasIt->second.rsrq);
  NS_LOG_INFO (this << " reporting serving cell "
               "RSRP " << (uint32_t) measResults.rsrpResult << " (" << servingMeasIt->second.rsrp << " dBm) "
               "RSRQ " << (uint32_t) measResults.rsrqResult << " (" << servingMeasIt->second.rsrq << " dB)");
  measResults.haveMeasResultNeighCells = false;
  std::map<uint8_t, VarMeasReport>::iterator measReportIt = m_varMeasReportList.find (measId);
  if (measReportIt == m_varMeasReportList.end ())
    {
      NS_LOG_ERROR ("no entry found in m_varMeasReportList for measId " << (uint32_t) measId);
    }
  else
    {
      if (!(measReportIt->second.cellsTriggeredList.empty ()))
        {
          std::multimap<double, uint16_t> sortedNeighCells;
          for (std::set<uint16_t>::iterator cellsTriggeredIt = measReportIt->second.cellsTriggeredList.begin ();
               cellsTriggeredIt != measReportIt->second.cellsTriggeredList.end ();
               ++cellsTriggeredIt)
            {
              uint16_t cellId = *cellsTriggeredIt;
              if (cellId != m_cellId)
                {
                  std::map<uint16_t, MeasValues>::iterator neighborMeasIt = m_storedMeasValues.find (cellId);
                  double triggerValue;
                  switch (reportConfigEutra.triggerQuantity)
                    {
                    case LteRrcSap::ReportConfigEutra::RSRP:
                      triggerValue = neighborMeasIt->second.rsrp;
                      break;
                    case LteRrcSap::ReportConfigEutra::RSRQ:
                      triggerValue = neighborMeasIt->second.rsrq;
                      break;
                    default:
                      NS_FATAL_ERROR ("unsupported triggerQuantity");
                      break;
                    }
                  sortedNeighCells.insert (std::pair<double, uint16_t> (triggerValue, cellId));
                }
            }

          std::multimap<double, uint16_t>::reverse_iterator sortedNeighCellsIt;
          uint32_t count;
          for (sortedNeighCellsIt = sortedNeighCells.rbegin (), count = 0;
               sortedNeighCellsIt != sortedNeighCells.rend () && count < reportConfigEutra.maxReportCells;
               ++sortedNeighCellsIt, ++count)
            {
              uint16_t cellId = sortedNeighCellsIt->second;
              std::map<uint16_t, MeasValues>::iterator neighborMeasIt = m_storedMeasValues.find (cellId);
              NS_ASSERT (neighborMeasIt != m_storedMeasValues.end ());
              LteRrcSap::MeasResultEutra measResultEutra;
              measResultEutra.physCellId = cellId;
              measResultEutra.haveCgiInfo = false;
              measResultEutra.haveRsrpResult = true;
              measResultEutra.rsrpResult = EutranMeasurementMapping::Dbm2RsrpRange (neighborMeasIt->second.rsrp);
              measResultEutra.haveRsrqResult = true;
              measResultEutra.rsrqResult = EutranMeasurementMapping::Db2RsrqRange (neighborMeasIt->second.rsrq);
              NS_LOG_INFO (this << " reporting neighbor cell " << (uint32_t) measResultEutra.physCellId 
                                << " RSRP " << (uint32_t) measResultEutra.rsrpResult
                                << " (" << neighborMeasIt->second.rsrp << " dBm)"
                                << " RSRQ " << (uint32_t) measResultEutra.rsrqResult
                                << " (" << neighborMeasIt->second.rsrq << " dB)");
              measResults.measResultListEutra.push_back (measResultEutra);
              measResults.haveMeasResultNeighCells = true;
            }
        }
      else
        {
          NS_LOG_WARN (this << " cellsTriggeredList is empty");
        }

      measResults.haveScellsMeas = false;
      std::map<uint16_t, MeasValues>::iterator sCellsMeasIt =  m_storedScellMeasValues.begin ();
      if (sCellsMeasIt != m_storedScellMeasValues.end ())
        {
          measResults.haveScellsMeas = true;
          measResults.measScellResultList.haveMeasurementResultsServingSCells = true;
          measResults.measScellResultList.haveMeasurementResultsNeighCell = false;


          for ( sCellsMeasIt = m_storedScellMeasValues.begin (); 
                sCellsMeasIt != m_storedScellMeasValues.end (); ++sCellsMeasIt)
            {
              LteRrcSap::MeasResultScell measResultScell;
              measResultScell.servFreqId = sCellsMeasIt->first;
              measResultScell.haveRsrpResult =  true;
              measResultScell.haveRsrqResult =  true;
              measResultScell.rsrpResult = EutranMeasurementMapping::Dbm2RsrpRange (sCellsMeasIt->second.rsrp);
              measResultScell.rsrqResult = EutranMeasurementMapping::Db2RsrqRange (sCellsMeasIt->second.rsrq); 
              measResults.measScellResultList.measResultScell.push_back (measResultScell);
            }
        }

      /*
       * The current LteRrcSap implementation is broken in that it does not
       * allow for infinite values of reportAmount, which is probably the most
       * reasonable setting. So we just always assume infinite reportAmount.
       */
      measReportIt->second.numberOfReportsSent++;
      measReportIt->second.periodicReportTimer.Cancel ();

      Time reportInterval;
      switch (reportConfigEutra.reportInterval)
        {
        case LteRrcSap::ReportConfigEutra::MS120:
          reportInterval = MilliSeconds (120);
          break;
        case LteRrcSap::ReportConfigEutra::MS240:
          reportInterval = MilliSeconds (240);
          break;
        case LteRrcSap::ReportConfigEutra::MS480:
          reportInterval = MilliSeconds (480);
          break;
        case LteRrcSap::ReportConfigEutra::MS640:
          reportInterval = MilliSeconds (640);
          break;
        case LteRrcSap::ReportConfigEutra::MS1024:
          reportInterval = MilliSeconds (1024);
          break;
        case LteRrcSap::ReportConfigEutra::MS2048:
          reportInterval = MilliSeconds (2048);
          break;
        case LteRrcSap::ReportConfigEutra::MS5120:
          reportInterval = MilliSeconds (5120);
          break;
        case LteRrcSap::ReportConfigEutra::MS10240:
          reportInterval = MilliSeconds (10240);
          break;
        case LteRrcSap::ReportConfigEutra::MIN1:
          reportInterval = Seconds (60);
          break;
        case LteRrcSap::ReportConfigEutra::MIN6:
          reportInterval = Seconds (360);
          break;
        case LteRrcSap::ReportConfigEutra::MIN12:
          reportInterval = Seconds (720);
          break;
        case LteRrcSap::ReportConfigEutra::MIN30:
          reportInterval = Seconds (1800);
          break;
        case LteRrcSap::ReportConfigEutra::MIN60:
          reportInterval = Seconds (3600);
          break;
        default:
          NS_FATAL_ERROR ("Unsupported reportInterval " << (uint16_t) reportConfigEutra.reportInterval);
          break;
        }

      // schedule the next measurement reporting
      measReportIt->second.periodicReportTimer 
        = Simulator::Schedule (reportInterval,
                               &LteUeRrc::SendMeasurementReport,
                               this, measId);

      // send the measurement report to eNodeB
      m_rrcSapUser->SendMeasurementReport (measurementReport);
    } 
}

void 
LteUeRrc::StartConnection ()
{
  NS_LOG_FUNCTION (this << m_imsi);
  //NS_ASSERT (m_hasReceivedMib);
  //NS_ASSERT (m_hasReceivedSib2);
  m_connectionPending = false; // reset the flag

  SwitchToState (IDLE_RANDOM_ACCESS);
  m_cmacSapProvider.at (0)->StartContentionBasedRandomAccessProcedure ();
}
void 
LteUeRrc::StartConnectionNb (bool edt)
{
  NS_LOG_FUNCTION (this << m_imsi);
  NS_ASSERT (m_hasReceivedMibNb);
  NS_ASSERT (m_hasReceivedSib2Nb);
  m_connectionPending = false; // reset the flag
  m_resumePending = false;
  SwitchToState (IDLE_RANDOM_ACCESS);
  m_cmacSapProvider.at (0)->StartRandomAccessProcedureNb(edt);
}
void 
LteUeRrc::LeaveConnectedMode ()
{
  NS_LOG_FUNCTION (this << m_imsi);
  m_leaveConnectedMode = true;
  m_storedMeasValues.clear ();
  ResetRlfParams ();

  std::map<uint8_t, LteRrcSap::MeasIdToAddMod>::iterator measIdIt;
  for (measIdIt = m_varMeasConfig.measIdList.begin ();
       measIdIt != m_varMeasConfig.measIdList.end (); ++measIdIt)
    {
      VarMeasReportListClear (measIdIt->second.measId);
    }
  m_varMeasConfig.measIdList.clear ();

  m_ccmRrcSapProvider->Reset ();

  for (uint32_t i = 0; i < m_numberOfComponentCarriers; i++)
    {
      m_cmacSapProvider.at (i)->Reset ();  // reset the MAC
    }

  m_drbMap.clear ();
  m_bid2DrbidMap.clear ();
  m_srb1 = nullptr;
  m_hasReceivedMib = false;
  m_hasReceivedSib1 = false;
  m_hasReceivedSib2 = false;

  for (uint32_t i = 0; i < m_numberOfComponentCarriers; i++)
    {
      m_cphySapProvider.at (i)->ResetPhyAfterRlf ();  //reset the PHY
    }
  SwitchToState (IDLE_START);
  // COMMENTED OUT FOR FIRST EVALUATION OF RANDOM ACCESS
  DoStartCellSelection (m_dlEarfcn);
  //Save the cell id UE was attached to
  StorePreviousCellId (m_cellId);
  m_cellId = 0;
  m_rnti = 0;
  m_srb0->m_rlc->SetRnti (m_rnti);
}

void
LteUeRrc::ConnectionTimeout ()
{
  NS_LOG_FUNCTION (this << m_imsi);
  ++m_connEstFailCount;
  if (m_connEstFailCount >= m_connEstFailCountLimit)
    {
      m_connectionTimeoutTrace (m_imsi, m_cellId, m_rnti, m_connEstFailCount);
      SwitchToState (CONNECTED_PHY_PROBLEM);
      //Assumption: The eNB connection request timer would expire
      //before the expiration of T300 at UE. Upon which, the eNB deletes
      //the UE context. Therefore, here we don't need to send the UE context
      //deletion request to the eNB.
      m_asSapUser->NotifyConnectionReleased ();
      m_connEstFailCount = 0;
    }
  else
    {
      for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
          {
            m_cmacSapProvider.at(i)->Reset (); // reset the MAC
          }
        m_hasReceivedSib2 = false;         // invalidate the previously received SIB2
        SwitchToState (IDLE_CAMPED_NORMALLY);
        m_srb0->m_rlc->DoReset();
        m_srb1->m_rlc->DoReset();
        m_connectionTimeoutTrace (m_imsi, m_cellId, m_rnti, m_connEstFailCount);
        //Following call to UE NAS will force the UE to immediately
        //perform the random access to the same cell again.
        m_asSapUser->NotifyConnectionFailed ();  // inform upper layer
    }
}

void
LteUeRrc::DisposeOldSrb1 ()
{
  NS_LOG_FUNCTION (this);
  m_srb1Old = 0;
}

uint8_t 
LteUeRrc::Bid2Drbid (uint8_t bid)
{
  std::map<uint8_t, uint8_t>::iterator it = m_bid2DrbidMap.find (bid);
  //NS_ASSERT_MSG (it != m_bid2DrbidMap.end (), "could not find BID " << bid);
  if (it == m_bid2DrbidMap.end ())
    {
      return 0;
    }
  else
    {
  return it->second;
    }
}

void
LteUeRrc::EnableSparsePhyClock (Ptr<LteEnbPhy> enbPhy)
{
  NS_LOG_FUNCTION (this << enbPhy);
  m_sparsePhyClock = true;
  m_enbPhySparse = enbPhy;
  if (enbPhy)
    {
      enbPhy->SetSparseClockEnabled (true);
    }
  // Align demand with the current state (AttachSuspended may already be in PSM).
  UpdateSparsePhyClock (m_state, m_state);
}

bool
LteUeRrc::GetSparsePhyClockEnabled () const
{
  return m_sparsePhyClock;
}

bool
LteUeRrc::StateNeedsPhyClock (State s) const
{
  // Deep sleep / energy-only TAU stub: no 1 ms air-interface clock.
  switch (s)
    {
    case IDLE_START:
    case IDLE_SUSPEND_PSM:
    case IDLE_SUSPEND_EDRX:
    case CONNECTED_TAU:
      return false;
    default:
      return true;
    }
}

void
LteUeRrc::UpdateSparsePhyClock (State oldState, State newState)
{
  if (!m_sparsePhyClock)
    {
      return;
    }
  const bool oldNeed = StateNeedsPhyClock (oldState);
  const bool newNeed = StateNeedsPhyClock (newState);
  // When oldState==newState (EnableSparsePhyClock bind), sync pause/demand.
  if (oldState == newState)
    {
      if (newNeed && !m_ueHoldsSparseDemand)
        {
          for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
            {
              if (m_cphySapProvider.at (i))
                {
                  m_cphySapProvider.at (i)->StartUp ();
                }
            }
          if (m_enbPhySparse)
            {
              m_enbPhySparse->AcquireSparseClockDemand ();
            }
          m_ueHoldsSparseDemand = true;
        }
      else if (!newNeed)
        {
          // Cancel any boot-time 1 ms UE PHY loop while idle/sleeping.
          for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
            {
              if (m_cphySapProvider.at (i))
                {
                  m_cphySapProvider.at (i)->ResetUlConfigured ();
                }
            }
          if (m_ueHoldsSparseDemand && m_enbPhySparse)
            {
              m_enbPhySparse->ReleaseSparseClockDemand ();
            }
          m_ueHoldsSparseDemand = false;
        }
      return;
    }

  if (oldNeed && !newNeed && m_ueHoldsSparseDemand)
    {
      for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
        {
          if (m_cphySapProvider.at (i))
            {
              m_cphySapProvider.at (i)->ResetUlConfigured ();
            }
        }
      if (m_enbPhySparse)
        {
          m_enbPhySparse->ReleaseSparseClockDemand ();
        }
      m_ueHoldsSparseDemand = false;
    }
  else if (!oldNeed && newNeed && !m_ueHoldsSparseDemand)
    {
      for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
        {
          if (m_cphySapProvider.at (i))
            {
              m_cphySapProvider.at (i)->StartUp ();
            }
        }
      if (m_enbPhySparse)
        {
          m_enbPhySparse->AcquireSparseClockDemand ();
        }
      m_ueHoldsSparseDemand = true;
    }
}

void 
LteUeRrc::SwitchToState (State newState)
{
  NS_LOG_FUNCTION (this << ToString (newState));
  State oldState = m_state;
  m_state = newState;
  NS_LOG_INFO (this << " IMSI " << m_imsi << " RNTI " << m_rnti << " UeRrc "
                    << ToString (oldState) << " --> " << ToString (newState));
  m_stateTransitionTrace (m_imsi, m_cellId, m_rnti, oldState, newState);
  UpdateSparsePhyClock (oldState, newState);
  if (oldState == CONNECTED_NORMALLY && newState != CONNECTED_NORMALLY)
    {
      StopCdrxCycle ();
    }

  switch (newState)
    {
    case IDLE_START:
      if (m_leaveConnectedMode)
        {
          NS_LOG_INFO ("Starting initial cell selection after RLF");
        }
      else
        {
          NS_FATAL_ERROR ("cannot switch to an initial state");
        }
      break;

    case IDLE_CELL_SEARCH:
    case IDLE_WAIT_MIB_SIB1:
    case IDLE_WAIT_SIB1:
      break;

    case IDLE_WAIT_MIB:
      // P2.3: after PSM, reacquire MIB-NB (TR 45.820) — bill DL for MibAcquireDuration
      if (IsPsmWakeMibState (oldState))
        {
          DoNotifyEnergyState (NbiotEnergyModel::PowerState::RRC_CONNECTED_RECEIVING_NPDSCH);
          m_mibWakeStart = Simulator::Now ();
          m_mibAcquireCount++;
          if (m_mibAcquireTimeout.IsPending ())
            {
              m_mibAcquireTimeout.Cancel ();
            }
          m_mibAcquireTimeout = Simulator::Schedule (m_mibAcquireDuration,
                                                    &LteUeRrc::OnMibAcquireDurationElapsed,
                                                    this);
        }
      break;

    case IDLE_CAMPED_NORMALLY:
      if (m_connectionPending)
        {
          SwitchToState (IDLE_WAIT_SIB2);
        }
      break;

    case IDLE_WAIT_SIB2:
      if (m_hasReceivedSib2)
        {
          NS_ASSERT (m_connectionPending);
          StartConnectionNb (m_useEdtPreamble);
        }
      break;

    case IDLE_RANDOM_ACCESS:
    case IDLE_CONNECTING:
    case CONNECTED_NORMALLY:
    case CONNECTED_HANDOVER:
    case CONNECTED_PHY_PROBLEM:
    case CONNECTED_REESTABLISHING:
      break;
    case IDLE_SUSPEND_EDRX:
      ReleaseCellRntiOnSuspend (oldState);
      if (m_eDrxTimeout.IsPending ())
        {
          m_eDrxTimeout.Cancel ();
        }
      if (m_psmTimeout.IsPending ())
        {
          m_psmTimeout.Cancel ();
        }
      if(oldState != IDLE_SUSPEND_EDRX){
        for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
          {
            if (m_cmacSapProvider.at(i))
              {
                m_cmacSapProvider.at(i)->NotifyEdrx(); // arm MAC eDRX / PO listen
              }
          }
        DoNotifyEnergyState(NbiotEnergyModel::PowerState::RRC_SUSPENDED_EDRX);
      }
      if(m_enablePSM){
        m_eDrxTimeout = Simulator::Schedule(m_t3324, &LteUeRrc::SwitchToState, this, IDLE_SUSPEND_PSM);
        if (oldState == IDLE_SUSPEND_EDRX)
          {
            for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
              {
                if (m_cmacSapProvider.at(i))
                  {
                    m_cmacSapProvider.at(i)->NotifyEdrx();
                  }
              }
          }
      }else{
        m_eDrxTimeout = Simulator::Schedule(m_t3324, &LteUeRrc::SwitchToState, this, IDLE_SUSPEND_EDRX);
      }
      break;
    case IDLE_SUSPEND_PSM:
      ReleaseCellRntiOnSuspend (oldState);
      // Move from eDRX to PSM (or enter PSM directly)
      if (m_eDrxTimeout.IsPending ())
        {
          m_eDrxTimeout.Cancel ();
        }
      if (m_psmTimeout.IsPending ())
        {
          m_psmTimeout.Cancel ();
        }
      if(oldState != IDLE_SUSPEND_PSM){
        for (uint16_t i = 0; i < m_numberOfComponentCarriers; i++)
          {
            if (m_cmacSapProvider.at(i))
              {
                m_cmacSapProvider.at(i)->NotifyPsm(); // cancel PO listen; arm PSM
              }
          }
        DoNotifyEnergyState(NbiotEnergyModel::PowerState::RRC_SUSPENDED_PSM);
      }
      {
        Time psmLeft = (oldState == IDLE_SUSPEND_EDRX && m_t3412 > m_t3324)
                           ? (m_t3412 - m_t3324)
                           : m_t3412;
        m_psmTimeout = Simulator::Schedule(psmLeft, &LteUeRrc::SwitchToState, this, CONNECTED_TAU);
      }
      break;
    case CONNECTED_TAU:
      // P2.2 stub (TS 24.301 periodic TAU): bill active energy for TauDuration,
      // then return to PSM unless MO data / connection is pending.
      if (oldState != CONNECTED_TAU)
        {
          m_tauCount++;
          DoNotifyEnergyState(NbiotEnergyModel::PowerState::RRC_CONNECTED_IDLE);
          if (m_tauTimeout.IsPending())
            {
              m_tauTimeout.Cancel();
            }
          m_tauTimeout = Simulator::Schedule(m_tauDuration, &LteUeRrc::FinishTauStub, this);
        }
      break;
    default:
      break;
    }
}


void
LteUeRrc::SaveScellUeMeasurements (uint16_t sCellId, double rsrp, double rsrq,
                                   bool useLayer3Filtering, uint16_t componentCarrierId)
{
  NS_LOG_FUNCTION (this << sCellId << componentCarrierId << rsrp << rsrq << useLayer3Filtering);
  if (sCellId == m_cellId)
    {

      std::map<uint16_t, MeasValues>::iterator storedMeasIt = m_storedScellMeasValues.find (componentCarrierId);

      if (storedMeasIt != m_storedScellMeasValues.end ())
        {
          if (useLayer3Filtering)
            {
              // F_n = (1-a) F_{n-1} + a M_n
              storedMeasIt->second.rsrp = (1 - m_varMeasConfig.aRsrp) * storedMeasIt->second.rsrp
                + m_varMeasConfig.aRsrp * rsrp;

              if (std::isnan (storedMeasIt->second.rsrq))
                {
                  // the previous RSRQ measurements provided UE PHY are invalid
                  storedMeasIt->second.rsrq = rsrq;   // replace it with unfiltered value
                }
              else
                {
                  storedMeasIt->second.rsrq = (1 - m_varMeasConfig.aRsrq) * storedMeasIt->second.rsrq
                    + m_varMeasConfig.aRsrq * rsrq;
                }
            }
          else
            {
              storedMeasIt->second.rsrp = rsrp;
              storedMeasIt->second.rsrq = rsrq;
            }
        }
      else
        {
          // first value is always unfiltered
          MeasValues v;
          v.rsrp = rsrp;
          v.rsrq = rsrq;
          std::pair<uint16_t, MeasValues> val (componentCarrierId, v);
          std::pair<std::map<uint16_t, MeasValues>::iterator, bool>
            ret = m_storedScellMeasValues.insert (val);
          NS_ASSERT_MSG (ret.second == true, "element already existed");
          storedMeasIt = ret.first;
        }

      NS_LOG_DEBUG (this << " IMSI " << m_imsi << " state " << ToString (m_state)
                    << ", measured cell " << sCellId
                    << ", carrier component Id " << componentCarrierId
                    << ", new RSRP " << rsrp << " stored " << storedMeasIt->second.rsrp
                    << ", new RSRQ " << rsrq << " stored " << storedMeasIt->second.rsrq);
      storedMeasIt->second.timestamp = Simulator::Now ();
    }
  else 
    {
      NS_LOG_DEBUG (this << " IMSI " << m_imsi << "measurement on SCC from not serving cell ");
    }

}   // end of void SaveUeMeasurements

void
LteUeRrc::RadioLinkFailureDetected ()
{
  NS_LOG_FUNCTION (this << m_imsi << m_rnti);
  m_radioLinkFailureTrace (m_imsi, m_cellId, m_rnti);
  SwitchToState (CONNECTED_PHY_PROBLEM);
  m_rrcSapUser->SendIdealUeContextRemoveRequest (m_rnti);
  m_asSapUser->NotifyConnectionReleased ();
}

void
LteUeRrc::DoNotifyInSync ()
{
  NS_LOG_FUNCTION (this << m_imsi);
  m_noOfSyncIndications++;
  NS_LOG_INFO ("noOfSyncIndications " << (uint16_t) m_noOfSyncIndications);
  m_phySyncDetectionTrace (m_imsi, m_rnti, m_cellId, "Notify in sync", m_noOfSyncIndications);
  if (m_noOfSyncIndications == m_n311)
    {
      ResetRlfParams ();
    }
}

void
LteUeRrc::DoNotifyOutOfSync ()
{
  NS_LOG_FUNCTION (this << m_imsi);
  m_noOfSyncIndications++;
  NS_LOG_INFO (this << " Total Number of Sync indications from PHY "
               << (uint16_t) m_noOfSyncIndications << "N310 value : " << (uint16_t) m_n310);
  m_phySyncDetectionTrace (m_imsi, m_rnti, m_cellId, "Notify out of sync", m_noOfSyncIndications);
  if (m_noOfSyncIndications == m_n310)
    {
      m_radioLinkFailureDetected = Simulator::Schedule (m_t310, &LteUeRrc::RadioLinkFailureDetected, this);
      if (m_radioLinkFailureDetected.IsPending ())
        {
          NS_LOG_INFO ("t310 started");
        }
      m_cphySapProvider.at (0)->StartInSnycDetection ();
      m_noOfSyncIndications = 0;
    }
}

void
LteUeRrc::DoResetSyncIndicationCounter ()
{
  NS_LOG_FUNCTION (this << m_imsi);

  NS_LOG_DEBUG ("The number of sync indication received by RRC from PHY: " << (uint16_t) m_noOfSyncIndications);
  m_noOfSyncIndications = 0;
}

void
LteUeRrc::ResetRlfParams ()
{
  NS_LOG_FUNCTION (this << m_imsi);
  m_radioLinkFailureDetected.Cancel ();
  m_noOfSyncIndications = 0;
  m_cphySapProvider.at (0)->ResetRlfParams ();
}

void
LteUeRrc::ArmCdrxInactivityTimer ()
{
  if (!m_enableCdrx || m_state != CONNECTED_NORMALLY)
    {
      return;
    }
  StopCdrxCycle ();
  if (m_cdrxInactivityEvent.IsPending ())
    {
      m_cdrxInactivityEvent.Cancel ();
    }
  m_cdrxInactivityEvent =
      Simulator::Schedule (m_cdrxInactivityTimer, &LteUeRrc::OnCdrxInactivityExpired, this);
}

void
LteUeRrc::OnCdrxInactivityExpired ()
{
  NS_LOG_FUNCTION (this);
  if (!m_enableCdrx || m_state != CONNECTED_NORMALLY)
    {
      return;
    }
  NS_ABORT_MSG_IF (m_cdrxOnDuration >= m_cdrxCycle,
                   "CdrxOnDuration must be shorter than CdrxCycle");
  m_cdrxActive = true;
  // Sleep until next On Duration (TS 36.321 DRX cycle stub).
  const Time sleep = m_cdrxCycle - m_cdrxOnDuration;
  DoNotifyEnergyState (NbiotEnergyModel::PowerState::RRC_SUSPENDED_DRX);
  m_cdrxCycleEvent = Simulator::Schedule (sleep, &LteUeRrc::StartCdrxOnDuration, this);
}

void
LteUeRrc::StartCdrxOnDuration ()
{
  NS_LOG_FUNCTION (this);
  if (!m_cdrxActive || m_state != CONNECTED_NORMALLY)
    {
      return;
    }
  m_cdrxOnCount++;
  DoNotifyEnergyState (NbiotEnergyModel::PowerState::RRC_CONNECTED_RECEIVING_NPDCCH);
  if (m_cdrxOnEndEvent.IsPending ())
    {
      m_cdrxOnEndEvent.Cancel ();
    }
  m_cdrxOnEndEvent =
      Simulator::Schedule (m_cdrxOnDuration, &LteUeRrc::EndCdrxOnDuration, this);
}

void
LteUeRrc::EndCdrxOnDuration ()
{
  NS_LOG_FUNCTION (this);
  if (!m_cdrxActive || m_state != CONNECTED_NORMALLY)
    {
      return;
    }
  DoNotifyEnergyState (NbiotEnergyModel::PowerState::RRC_SUSPENDED_DRX);
  const Time sleep = m_cdrxCycle - m_cdrxOnDuration;
  m_cdrxCycleEvent = Simulator::Schedule (sleep, &LteUeRrc::StartCdrxOnDuration, this);
}

void
LteUeRrc::StopCdrxCycle ()
{
  NS_LOG_FUNCTION (this);
  m_cdrxActive = false;
  if (m_cdrxInactivityEvent.IsPending ())
    {
      m_cdrxInactivityEvent.Cancel ();
    }
  if (m_cdrxCycleEvent.IsPending ())
    {
      m_cdrxCycleEvent.Cancel ();
    }
  if (m_cdrxOnEndEvent.IsPending ())
    {
      m_cdrxOnEndEvent.Cancel ();
    }
}

uint32_t
LteUeRrc::GetCdrxOnCount () const
{
  return m_cdrxOnCount;
}

void
LteUeRrc::StartCdrxForTest ()
{
  NS_LOG_FUNCTION (this);
  m_enableCdrx = true;
  SwitchToState (CONNECTED_NORMALLY);
  DoNotifyEnergyState (NbiotEnergyModel::PowerState::RRC_CONNECTED_IDLE);
  ArmCdrxInactivityTimer ();
}

void 
LteUeRrc::DoNotifyEnergyState(NbiotEnergyModel::PowerState state){
  // MAC schedules "back to CONNECTED_IDLE" a few ms ahead (end of NPRACH, NPUSCH F2,
  // NPDSCH). If the RRC has meanwhile suspended the UE (release received), that
  // event must not pull the UE out of its idle sleep state.
  if (state == NbiotEnergyModel::PowerState::RRC_CONNECTED_IDLE && !m_purInProgress)
    {
      if (m_state == IDLE_SUSPEND_EDRX)
        {
          state = NbiotEnergyModel::PowerState::RRC_SUSPENDED_EDRX;
        }
      else if (m_state == IDLE_SUSPEND_PSM)
        {
          state = NbiotEnergyModel::PowerState::RRC_SUSPENDED_PSM;
        }
    }
  m_energyModel.DoNotifyStateChange(state);
  // Optional per-transition timeline (analysis only; does not affect the simulation).
  if (m_logging && m_logEnergyTimeline)
    {
      std::ofstream tl ((m_logdir + "EnergyTimeline.csv").c_str (), std::ios_base::app);
      tl << m_imsi << "," << Simulator::Now ().GetMicroSeconds () << "," << static_cast<int> (state) << "\n";
    }
  // drx-InactivityTimer (TS 36.321 5.7) restarts on scheduled data, not on PDCCH
  // monitoring. Search-space ends also return to RRC_CONNECTED_IDLE; restarting the timer
  // there (every search-space period) kept any timer longer than that from expiring.
  using Ps = NbiotEnergyModel::PowerState;
  if (state == Ps::RRC_CONNECTED_SENDING_NPUSCH || state == Ps::RRC_CONNECTED_SENDING_NPUSCH_F2
      || state == Ps::RRC_CONNECTED_RECEIVING_NPDSCH)
    {
      m_cdrxDataSinceArm = true;
    }
  // After connected activity settles to idle, arm cDRX inactivity.
  if (state == Ps::RRC_CONNECTED_IDLE && m_enableCdrx && m_state == CONNECTED_NORMALLY
      && !m_cdrxActive && (m_cdrxDataSinceArm || !m_cdrxInactivityEvent.IsPending ()))
    {
      m_cdrxDataSinceArm = false;
      ArmCdrxInactivityTimer ();
    }
}
NbiotEnergyModel::PowerState
LteUeRrc::DoGetEnergyState(){
  return m_energyModel.DoGetState();
}

void LteUeRrc::AttachSuspendedNb(uint64_t resumeId, uint16_t cellid, uint32_t dlEarfcn, LteRrcSap::RadioResourceConfigDedicated rrcd, NbIotRrcSap::SystemInformationBlockType1Nb sib1, NbIotRrcSap::SystemInformationNb si){
  m_resumeId = resumeId;
  DoForceCampedOnEnb(cellid, dlEarfcn);
  DoRecvSystemInformationBlockType1Nb(cellid, sib1);
  SwitchToState(IDLE_CONNECTING);
  DoRecvSystemInformationNb(si);
  ApplyRadioResourceConfigDedicated (rrcd);
  m_leaveConnectedMode = false;
  m_asSapUser->NotifyConnectionSuccessful ();
  m_cmacSapProvider.at (0)->NotifyConnectionSuccessful ();
  m_hasReceivedSib1Nb = true;
  m_hasReceivedSib2Nb = true;
  SwitchToState(IDLE_SUSPEND_PSM);
  m_asSapUser->NotifyConnectionSuspended();
}

NbiotEnergyModel::PowerState
LteUeRrc::GetSuspendEnergyState () const
{
  // First suspend state is eDRX (T3324); PSM follows when T3324 expires.
  if (m_enableEDRX)
    {
      return NbiotEnergyModel::PowerState::RRC_SUSPENDED_EDRX;
    }
  if (m_enablePSM)
    {
      return NbiotEnergyModel::PowerState::RRC_SUSPENDED_PSM;
    }
  // Neither eDRX nor PSM: idle-mode paging DRX (same light-sleep state).
  return NbiotEnergyModel::PowerState::RRC_SUSPENDED_EDRX;
}

void
LteUeRrc::ReleaseCellRntiOnSuspend (State oldState)
{
  // The C-RNTI is released with the connection (TS 36.331): a suspended UE must not keep
  // matching DCIs or RRC messages that the eNB now addresses to another UE with the same
  // RNTI. A new (temporary) C-RNTI is assigned by the next random-access response.
  if (oldState == IDLE_SUSPEND_EDRX || oldState == IDLE_SUSPEND_PSM)
    {
      return;
    }
  m_rnti = 0;
  // PHY: an RNTI the eNB never allocates here (RNTI 0 is used by broadcast/RA DCIs, so it
  // would make the PHY accept them). Restored by the next random-access response.
  const uint16_t kNoCrnti = 0xFFFD;
  for (uint16_t i = 0; i < m_cphySapProvider.size (); i++)
    {
      m_cphySapProvider.at (i)->SetRnti (kNoCrnti);
    }
}

void
LteUeRrc::EnterIdleSuspend ()
{
  NS_LOG_FUNCTION (this);
  if (m_enableEDRX)
    {
      SwitchToState (IDLE_SUSPEND_EDRX);
    }
  else if (m_enablePSM)
    {
      SwitchToState (IDLE_SUSPEND_PSM);
    }
  else
    {
      // Neither eDRX nor PSM negotiated: the UE is still released to RRC idle and
      // monitors paging with the ordinary DRX cycle (PagingCycle, TS 36.304), not the
      // connected-mode search space.
      SwitchToState (IDLE_SUSPEND_EDRX);
    }
}

uint16_t
LteUeRrc::GetEdtTbsBitsForSizeCheck () const
{
  if (!m_cmacSapProvider.empty () && m_cmacSapProvider.at (0) != nullptr)
    {
      const uint16_t bits = m_cmacSapProvider.at (0)->GetEdtTbsBits ();
      if (bits > 0)
        {
          return bits;
        }
    }
  return 1000;
}

bool
LteUeRrc::IsPurTimingAndRsrpValid () const
{
  if (!m_purConfig.present)
    {
      return false;
    }
  // A PUR configuration is valid only in the cell that provided it (TS 36.331 5.3.3.19).
  if (m_purConfigCellId != 0 && m_cellId != m_purConfigCellId)
    {
      return false;
    }
  if (!m_cmacSapProvider.empty () && m_cmacSapProvider.at (0) != nullptr
      && !m_cmacSapProvider.at (0)->IsPurTimeAlignmentValid ())
    {
      return false;
    }
  if (!m_purConfig.rsrpChangeThresholdConfigured)
    {
      return true;
    }
  if (std::isnan (m_purRefRsrp))
    {
      return true;
    }
  if (m_cmacSapProvider.empty () || m_cmacSapProvider.at (0) == nullptr)
    {
      return true;
    }
  const double now = m_cmacSapProvider.at (0)->GetRsrp ();
  if (std::isnan (now))
    {
      return true;
    }
  const double delta = now - m_purRefRsrp;
  return (delta <= m_purConfig.increaseThreshDb) && (delta >= -m_purConfig.decreaseThreshDb);
}

void
LteUeRrc::FallBackToResumeFromSuspend (const char* reason)
{
  NS_LOG_FUNCTION (this << reason);
  if (m_state == IDLE_SUSPEND_PSM)
    {
      if (m_psmTimeout.IsPending ())
        {
          m_psmTimeout.Cancel ();
        }
      m_hasReceivedMibNb = false;
      m_resumePending = true;
      if (m_cellId != 0)
        {
          m_cphySapProvider.at (0)->SynchronizeWithEnb (m_cellId, m_dlEarfcn);
          if (m_ulEarfcn != 0)
            {
              m_cphySapProvider.at (0)->ConfigureUplink (m_ulEarfcn, m_ulBandwidth);
            }
        }
      SwitchToState (IDLE_WAIT_MIB);
    }
  else if (m_state == IDLE_SUSPEND_EDRX)
    {
      if (m_eDrxTimeout.IsPending ())
        {
          m_eDrxTimeout.Cancel ();
        }
      StartConnectionNb (m_useEdtPreamble);
    }
}

uint64_t
LteUeRrc::MsUntilNextPurOccasion () const
{
  if (!m_purConfig.present || m_purConfig.periodicityMs == 0)
    {
      return 0;
    }
  if (m_purConfigTime.IsZero ())
    {
      return 0;
    }
  const uint64_t period = m_purConfig.periodicityMs;
  const int64_t elapsed = (Simulator::Now () - m_purConfigTime).GetMilliSeconds ();
  if (elapsed <= 0)
    {
      return 0;
    }
  const uint64_t rem = static_cast<uint64_t> (elapsed) % period;
  return (rem == 0) ? 0 : (period - rem);
}

void
LteUeRrc::ReleasePurConfig (const char* reason)
{
  NS_LOG_FUNCTION (this << reason);
  m_purConfig.present = false;
  m_purConsecutiveSkips = 0;
  if (m_purOccasionEvent.IsPending ())
    {
      m_purOccasionEvent.Cancel ();
    }
  if (m_logging)
    {
      std::cout << "UE IMSI " << m_imsi << " ReleasePur reason=" << reason << std::endl;
    }
}

void 
LteUeRrc::InitiateTransmissionUsingPur ()
{
  NS_LOG_FUNCTION (this);
  NS_ASSERT (m_purConfig.present);
  NS_ASSERT (!m_packetStored.empty ());

  if (!IsPurTimingAndRsrpValid ())
    {
      // §5.3.3.1c / §5.3.3.19: do not initiate PUR; resume instead.
      FallBackToResumeFromSuspend ("purValidityFailed");
      return;
    }

  m_purInProgress = true;
  m_connectStartTime = Simulator::Now ();

  // Align to next PUR occasion (TS 36.331 periodicity), stay in suspend until then.
  const uint64_t waitMs = MsUntilNextPurOccasion ();
  if (m_purOccasionEvent.IsPending ())
    {
      m_purOccasionEvent.Cancel ();
    }
  if (waitMs > 0)
    {
      m_purOccasionEvent = Simulator::Schedule (MilliSeconds (waitMs),
                                                 &LteUeRrc::ExecutePurUlTransmission, this);
    }
  else
    {
      ExecutePurUlTransmission ();
    }
}

void
LteUeRrc::ExecutePurUlTransmission ()
{
  NS_LOG_FUNCTION (this);
  if (!m_purInProgress || !m_purConfig.present || m_packetStored.empty ())
    {
      m_purInProgress = false;
      return;
    }
  if (!IsPurTimingAndRsrpValid ())
    {
      m_purInProgress = false;
      FallBackToResumeFromSuspend ("purValidityFailedAtOccasion");
      return;
    }

  // PUR grant airtime. TS 36.331 PUR-Config carries the TBS and NPUSCH repetitions for
  // the UE's coverage; a fixed 16 ms grant made PUR cost the same at CE0, CE1 and CE2.
  // Like Msg3/EDT (sent before the eNB has a fresh RSRP report, NbiotScheduler), size it
  // with the NPUSCH AMC at the representative MCL of the UE's CE level.
  {
    static NbiotAmc purAmc;
    double mcl = 144.0;
    const auto ce = m_cmacSapProvider.at (0)->GetCoverageEnhancementLevel ();
    if (ce == NbIotRrcSap::NprachParametersNb::CoverageEnhancementLevel::two)
      {
        mcl = 164.0;
      }
    else if (ce == NbIotRrcSap::NprachParametersNb::CoverageEnhancementLevel::one)
      {
        mcl = 154.0;
      }
    const uint32_t tbsBits =
        std::min<uint32_t> ((10 + m_packetStored.front ()->GetSize ()) * 8, m_purConfig.maxTbsBits);
    const int sf = purAmc.getMsg3Subframes (mcl, static_cast<int> (tbsBits), 15000, 15);
    if (sf > 0)
      {
        m_purConfig.npuschTxDurationMs = static_cast<uint32_t> (sf);
      }
  }

  DoNotifyEnergyState (NbiotEnergyModel::PowerState::RRC_CONNECTED_SENDING_NPUSCH);

  // After NPUSCH air time, listen for PUR response (NPDCCH proxy) until ACK / timeout.
  if (m_purResponseListenEvent.IsPending ())
    {
      m_purResponseListenEvent.Cancel ();
    }
  m_purResponseListenEvent =
      Simulator::Schedule (MilliSeconds (m_purConfig.npuschTxDurationMs),
                           &LteUeRrc::DoNotifyEnergyState,
                           this,
                           NbiotEnergyModel::PowerState::RRC_CONNECTED_RECEIVING_NPDCCH);

  // MAC owns pur-ResponseWindowTimer (36.321 §5.4.7.1): TX end + 4 ms + window.
  m_cmacSapProvider.at (0)->StartPurUlTransmission (m_purConfig.npuschTxDurationMs);

  NbIotRrcSap::PurUlTransmissionNb msg;
  msg.resumeIdentity = m_resumeId;
  msg.purRnti = m_purConfig.purRnti;
  msg.dedicatedInfoNas = m_packetStored.front ();
  // AS RAI only if this is the sole buffered UL SDU (36.321 §5.4.8).
  msg.rai = m_enableRai && (m_packetStored.size () == 1)
            && !NbIotHasMoreDataTag (m_packetStored.front ());
  m_rrcSapUser->SendPurUlTransmissionNb (msg);
}

void
LteUeRrc::DoNotifyPurTransmissionFailed ()
{
  NS_LOG_FUNCTION (this);
  OnPurResponseWindowExpired ();
}

void
LteUeRrc::OnPurResponseWindowExpired ()
{
  NS_LOG_FUNCTION (this);
  if (!m_purInProgress)
    {
      return;
    }
  m_purInProgress = false;
  if (m_purResponseListenEvent.IsPending ())
    {
      m_purResponseListenEvent.Cancel ();
    }
  DoNotifyEnergyState (GetSuspendEnergyState ());

  ++m_purConsecutiveSkips;
  if (m_purConfig.implicitReleaseAfter > 0
      && m_purConsecutiveSkips >= m_purConfig.implicitReleaseAfter)
    {
      ReleasePurConfig ("implicitReleaseAfter");
    }

  FallBackToResumeFromSuspend ("purResponseWindowExpired");
}

void
LteUeRrc::DoRecvPurAckNb (NbIotRrcSap::PurAckNb msg)
{
  NS_LOG_FUNCTION (this);
  if (!m_purInProgress)
    {
      return;
    }
  // Stop MAC response window (L1/ACK success path, 36.321 §5.4.7.1).
  m_cmacSapProvider.at (0)->NotifyPurAckReceived ();
  if (m_purResponseListenEvent.IsPending ())
    {
      m_purResponseListenEvent.Cancel ();
    }
  m_purInProgress = false;

  if (msg.ack)
    {
      m_purConsecutiveSkips = 0;
      if (!m_packetStored.empty ())
        {
          m_packetStored.erase (m_packetStored.begin ());
        }
      if (m_logging)
        {
          LogRA (true, Simulator::Now () - m_connectStartTime);
        }
      EnterIdleSuspend ();

      // Further buffered SDUs: another PUR occasion if still eligible, else resume/RA.
      if (!m_packetStored.empty ()
          && (m_state == IDLE_SUSPEND_PSM || m_state == IDLE_SUSPEND_EDRX)
          && m_enablePur && m_purConfig.present && !m_purInProgress
          && IsPurTimingAndRsrpValid ())
        {
          if (m_packetStored.front ()->GetSize () <= m_purConfig.maxPayloadBytes)
            {
              InitiateTransmissionUsingPur ();
            }
          else
            {
              FallBackToResumeFromSuspend ("purRemainderOversized");
            }
        }
    }
  else
    {
      OnPurResponseWindowExpired ();
    }
}

void
LteUeRrc::ConfigurePur (NbIotRrcSap::PurConfigNb cfg)
{
  m_purConfig = cfg;
  m_purConfigTime = Simulator::Now ();
  m_purConfigCellId = m_cellId;
  m_purConsecutiveSkips = 0;
  if (!m_cmacSapProvider.empty () && m_cmacSapProvider.at (0) != nullptr)
    {
      m_cmacSapProvider.at (0)->ConfigurePur (cfg.purRnti, cfg.responseWindowMs,
                                               cfg.timeAlignmentTimerMs);
      m_purRefRsrp = m_cmacSapProvider.at (0)->GetRsrp ();
    }
  else
    {
      m_purRefRsrp = std::numeric_limits<double>::quiet_NaN ();
    }
}

const NbIotRrcSap::PurConfigNb&
LteUeRrc::GetPurConfig () const
{
  return m_purConfig;
}

uint64_t
LteUeRrc::GetResumeId () const
{
  return m_resumeId;
}

bool LteUeRrc::DoGetEdtEnabled(){
  return m_edt;
}

void LteUeRrc::EnableLogging(){
  m_logging = true;
}

} // namespace ns3

