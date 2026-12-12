/* -*-  Mode: C++; c-file-style: "gnu"; indent-tabs-mode:nil; -*- */
/*
 * Copyright (c) 2011-2018 Centre Tecnologic de Telecomunicacions de Catalunya (CTTC), 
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
 * Authors: Jaume Nin <jaume.nin@cttc.cat>
 *          Manuel Requena <manuel.requena@cttc.es>
 *          Tim Gebauer <tim.gebauer@tu-dortmund.de> (NB-IoT Extension)
 *          Pascal Jörke <pascal.joerke@tu-dortmund.de>
 */

#include "ns3/core-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/internet-module.h"
#include "ns3/applications-module.h"
#include "ns3/mobility-module.h"
#include "ns3/config-store-module.h"
#include "ns3/random-variable-stream.h"
#include "ns3/lte-module.h"
#include "ns3/nb-iot-rai-tag.h"
#include <ns3/winner-plus-propagation-loss-model.h>
//#include "ns3/gtk-config-store.h"
#include <chrono>
#include <iomanip>
#include <stdlib.h>
#include <ctime>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>
using namespace ns3;

NS_LOG_COMPONENT_DEFINE ("LenaNb5G");

/**
 * P3.2: multi/burst UL — N packets per session, sessions every sessionPeriod.
 */
/**
 * Zero-size byte tag carrying a unique UL application sequence number, so a UL SDU
 * that reaches the server twice (PUR ACK lost -> Resume resend) is counted once.
 */
class NbIotUlSeqTag : public Tag
{
public:
  static TypeId GetTypeId ()
  {
    static TypeId tid = TypeId ("ns3::NbIotUlSeqTag").SetParent<Tag> ().AddConstructor<NbIotUlSeqTag> ();
    return tid;
  }
  TypeId GetInstanceTypeId () const override
  {
    return GetTypeId ();
  }
  uint32_t GetSerializedSize () const override
  {
    return 8;
  }
  void Serialize (TagBuffer i) const override
  {
    i.WriteU64 (m_seq);
  }
  void Deserialize (TagBuffer i) override
  {
    m_seq = i.ReadU64 ();
  }
  void Print (std::ostream& os) const override
  {
    os << "seq=" << m_seq;
  }
  uint64_t m_seq{0}; ///< unique UL sequence number
};

static uint64_t g_ulNextSeq = 1;

/// Attach a fresh sequence tag to an outgoing UL packet (byte tags may be added to const packets).
static void
TagUlPacket (Ptr<const Packet> p)
{
  NbIotUlSeqTag tag;
  tag.m_seq = g_ulNextSeq++;
  p->AddByteTag (tag);
}

class NbIotSessionTrafficApp : public Application
{
public:
  NbIotSessionTrafficApp ()
    : m_socket (0),
      m_peer (Ipv4Address::GetAny (), 0),
      m_port (0),
      m_pktSize (49),
      m_packetsPerSession (1),
      m_sentInSession (0),
      m_sessionsDone (0),
      m_maxSessions (0),
      m_totalSent (0),
      m_running (false)
  {
  }

  void Configure (InetSocketAddress peer,
                  uint32_t pktSize,
                  uint32_t packetsPerSession,
                  Time burstGap,
                  Time sessionPeriod,
                  uint32_t maxSessions)
  {
    m_peer = peer;
    m_port = peer.GetPort ();
    m_pktSize = pktSize;
    m_packetsPerSession = std::max<uint32_t> (1, packetsPerSession);
    m_burstGap = burstGap;
    m_sessionPeriod = sessionPeriod;
    m_maxSessions = maxSessions; // 0 = unlimited until Stop
  }

  uint64_t GetTotalSent () const
  {
    return m_totalSent;
  }

private:
  virtual void StartApplication ()
  {
    m_running = true;
    if (!m_socket)
      {
        m_socket = Socket::CreateSocket (GetNode (), UdpSocketFactory::GetTypeId ());
        m_socket->Bind ();
        m_socket->Connect (m_peer);
      }
    ScheduleSession ();
  }

  virtual void StopApplication ()
  {
    m_running = false;
    if (m_sessionEvent.IsPending ())
      {
        m_sessionEvent.Cancel ();
      }
    if (m_pktEvent.IsPending ())
      {
        m_pktEvent.Cancel ();
      }
    if (m_socket)
      {
        m_socket->Close ();
        m_socket = 0;
      }
  }

  void ScheduleSession ()
  {
    if (!m_running)
      {
        return;
      }
    if (m_maxSessions > 0 && m_sessionsDone >= m_maxSessions)
      {
        return;
      }
    m_sentInSession = 0;
    SendOne ();
  }

  void SendOne ()
  {
    if (!m_running || !m_socket)
      {
        return;
      }
    Ptr<Packet> p = Create<Packet> (m_pktSize);
    TagUlPacket (p);
    if (m_sentInSession + 1 < m_packetsPerSession)
      {
        p->AddByteTag (NbIotMoreDataTag ()); // more UL data follows in this session
      }
    m_socket->Send (p);
    ++m_totalSent;
    ++m_sentInSession;
    if (m_sentInSession < m_packetsPerSession)
      {
        m_pktEvent = Simulator::Schedule (m_burstGap, &NbIotSessionTrafficApp::SendOne, this);
      }
    else
      {
        ++m_sessionsDone;
        m_sessionEvent =
            Simulator::Schedule (m_sessionPeriod, &NbIotSessionTrafficApp::ScheduleSession, this);
      }
  }

  Ptr<Socket> m_socket;
  InetSocketAddress m_peer;
  uint16_t m_port;
  uint32_t m_pktSize;
  uint32_t m_packetsPerSession;
  uint32_t m_sentInSession;
  uint32_t m_sessionsDone;
  uint32_t m_maxSessions;
  uint64_t m_totalSent;
  Time m_burstGap;
  Time m_sessionPeriod;
  EventId m_sessionEvent;
  EventId m_pktEvent;
  bool m_running;
};

static uint64_t g_ulOffered = 0;
static uint64_t g_ulDelivered = 0;
// Unique delivered UL packets (by ns-3 packet UID): a PUR SDU whose ACK is lost is
// resent via Resume and must not be counted twice.
static std::set<uint64_t> g_ulSeenUids;
static uint64_t g_ulDuplicates = 0;

static void
CountUniqueUlDelivery (Ptr<const Packet> p)
{
  // Prefer the application sequence tag; fall back to the packet UID if it was lost.
  NbIotUlSeqTag tag;
  const uint64_t key = p->FindFirstMatchingByteTag (tag) ? (tag.m_seq | (1ULL << 63))
                                                         : p->GetUid ();
  if (g_ulSeenUids.insert (key).second)
    {
      ++g_ulDelivered;
    }
  else
    {
      ++g_ulDuplicates;
    }
}

/**
 * UDP echo with configurable processing delay (app ACK delay OFAT).
 * When delay is zero, behaves like an immediate echo.
 */
class NbIotDelayedEchoServer : public Application
{
public:
  NbIotDelayedEchoServer ()
    : m_socket (0),
      m_port (9),
      m_delay (Seconds (0)),
      m_running (false)
  {
  }

  void Configure (uint16_t port, Time delay)
  {
    m_port = port;
    m_delay = delay;
  }

private:
  virtual void StartApplication ()
  {
    m_running = true;
    m_socket = Socket::CreateSocket (GetNode (), UdpSocketFactory::GetTypeId ());
    InetSocketAddress local = InetSocketAddress (Ipv4Address::GetAny (), m_port);
    if (m_socket->Bind (local) == -1)
      {
        NS_FATAL_ERROR ("NbIotDelayedEchoServer bind failed");
      }
    m_socket->SetRecvCallback (MakeCallback (&NbIotDelayedEchoServer::HandleRead, this));
  }

  virtual void StopApplication ()
  {
    m_running = false;
    if (m_socket)
      {
        m_socket->SetRecvCallback (MakeNullCallback<void, Ptr<Socket>> ());
        m_socket->Close ();
        m_socket = 0;
      }
  }

  void HandleRead (Ptr<Socket> socket)
  {
    Address from;
    while (Ptr<Packet> packet = socket->RecvFrom (from))
      {
        m_rxTrace (packet);
        CountUniqueUlDelivery (packet);
        Ptr<Packet> reply = packet->Copy ();
        reply->RemoveAllPacketTags ();
        reply->RemoveAllByteTags ();
        if (m_delay.IsZero ())
          {
            socket->SendTo (reply, 0, from);
          }
        else
          {
            Simulator::Schedule (m_delay, &NbIotDelayedEchoServer::SendReply, this, socket, reply,
                                 from);
          }
      }
  }

  void SendReply (Ptr<Socket> socket, Ptr<Packet> reply, Address from)
  {
    if (!m_running || !socket)
      {
        return;
      }
    socket->SendTo (reply, 0, from);
  }

  Ptr<Socket> m_socket;
  uint16_t m_port;
  Time m_delay;
  bool m_running;
  TracedCallback<Ptr<const Packet>> m_rxTrace;

public:
  TracedCallback<Ptr<const Packet>>& GetRxTrace ()
  {
    return m_rxTrace;
  }
};

static void
CountUlOffered (Ptr<const Packet> p, const Address& /*from*/, const Address& /*to*/)
{
  TagUlPacket (p);
  ++g_ulOffered;
}

static void
CountUlDelivered (Ptr<const Packet> p, const Address& /*from*/)
{
  CountUniqueUlDelivery (p);
}

static WinnerPlusEnvironmentType
ParseWinnerEnvironment (const std::string& s)
{
  if (s == "UMa" || s == "UrbanMacro")
    {
      return UMaEnvironment;
    }
  if (s == "UMi" || s == "UrbanMicro")
    {
      return UMiEnvironment;
    }
  if (s == "SMa" || s == "SuburbanMacro")
    {
      return SMaEnvironment;
    }
  if (s == "O2Ia" || s == "OutdoorToIndoorA")
    {
      return O2IaEnvironment;
    }
  if (s == "O2Ib" || s == "OutdoorToIndoorB")
    {
      return O2IbEnvironment;
    }
  NS_FATAL_ERROR ("environment must be UMa|UMi|SMa|O2Ia|O2Ib (or UrbanMacro/…), got " << s);
  return UMaEnvironment;
}

struct CellKpiBucket
{
  uint64_t raSuccess = 0;
  uint64_t raFail = 0;
  double raDelaySumMs = 0.0;
  uint64_t dataTx = 0;
  uint64_t dataRx = 0;
  std::map<uint64_t, double> energySpent;
  std::map<uint64_t, int> ceLevel;
};

static void
AccumulateCeCounts (const std::map<uint64_t, int>& ceLevel,
                    uint32_t& ce0, uint32_t& ce1, uint32_t& ce2, uint32_t& ceOther)
{
  ce0 = ce1 = ce2 = ceOther = 0;
  for (const auto& kv : ceLevel)
    {
      if (kv.second == 0)
        {
          ++ce0;
        }
      else if (kv.second == 1)
        {
          ++ce1;
        }
      else if (kv.second == 2)
        {
          ++ce2;
        }
      else
        {
          ++ceOther;
        }
    }
}

static double
MeanEnergy (const std::map<uint64_t, double>& energySpent)
{
  if (energySpent.empty ())
    {
      return 0.0;
    }
  double sum = 0.0;
  for (const auto& kv : energySpent)
    {
      sum += kv.second;
    }
  return sum / energySpent.size ();
}

static void
WriteKpiSummary (const std::string& logdir,
                 const std::string& kpiPath,
                 uint32_t numUeEval,
                 double cellSize,
                 double enbHeight,
                 const std::string& environment,
                 bool lineOfSight,
                 uint32_t numOutdoor,
                 uint32_t numIndoor,
                 uint32_t numDeep,
                 double wallSeconds,
                 uint32_t numEnb,
                 double enbDist,
                 int ceLevelCli,
                 bool errorModel,
                 double dataBlerFloor,
                 double ctrlErrorFloor,
                 bool forceResumeNeighbor,
                 bool retrieveResumeContext,
                 bool ciot,
                 bool edt,
                 bool pur,
                 bool rai)
{
  CellKpiBucket all;
  std::map<uint16_t, CellKpiBucket> byCell;

  auto cellOf = [] (const std::string& cellS) -> uint16_t {
    if (cellS.empty ())
      {
        return 0;
      }
    try
      {
        return static_cast<uint16_t> (std::stoul (cellS));
      }
    catch (...)
      {
        return 0;
      }
  };

  {
    std::ifstream ra (logdir + "RA.log");
    std::string line;
    while (std::getline (ra, line))
      {
        if (line.empty ())
          {
            continue;
          }
        std::stringstream ss (line);
        std::string imsiS, b, c, cellS;
        if (!std::getline (ss, imsiS, ',') || !std::getline (ss, b, ','))
          {
            continue;
          }
        std::getline (ss, c, ',');
        std::getline (ss, cellS, ',');
        // Fail: imsi,-1[,cellId]  Success: imsi,ce,delay[,cellId]
        if (b == "-1")
          {
            const uint16_t cellId = cellOf (c.empty () ? cellS : c);
            ++all.raFail;
            if (cellId != 0)
              {
                ++byCell[cellId].raFail;
              }
            continue;
          }
        if (!c.empty ())
          {
            const uint16_t cellId = cellOf (cellS);
            ++all.raSuccess;
            all.raDelaySumMs += std::stod (c);
            if (cellId != 0)
              {
                ++byCell[cellId].raSuccess;
                byCell[cellId].raDelaySumMs += std::stod (c);
              }
          }
      }
  }

  {
    std::ifstream dt (logdir + "DataTrans.log");
    std::string line;
    while (std::getline (dt, line))
      {
        if (line.empty ())
          {
            continue;
          }
        std::stringstream ss (line);
        std::string imsiS, tS, cellS;
        if (!std::getline (ss, imsiS, ',') || !std::getline (ss, tS, ','))
          {
            continue;
          }
        std::getline (ss, cellS, ',');
        ++all.dataTx;
        const uint16_t cellId = cellOf (cellS);
        if (cellId != 0)
          {
            ++byCell[cellId].dataTx;
          }
      }
  }

  {
    std::ifstream dr (logdir + "DataRecep.log");
    std::string line;
    while (std::getline (dr, line))
      {
        if (line.empty ())
          {
            continue;
          }
        std::stringstream ss (line);
        std::string imsiS, tS, cellS;
        if (!std::getline (ss, imsiS, ',') || !std::getline (ss, tS, ','))
          {
            continue;
          }
        std::getline (ss, cellS, ',');
        ++all.dataRx;
        const uint16_t cellId = cellOf (cellS);
        if (cellId != 0)
          {
            ++byCell[cellId].dataRx;
          }
      }
  }

  {
    std::ifstream en (logdir + "Energy.log");
    std::string line;
    while (std::getline (en, line))
      {
        if (line.empty ())
          {
            continue;
          }
        std::stringstream ss (line);
        std::string imsiS, ceS, remS, fracS, cellS;
        if (!std::getline (ss, imsiS, ',') || !std::getline (ss, ceS, ',')
            || !std::getline (ss, remS, ',') || !std::getline (ss, fracS, ','))
          {
            continue;
          }
        std::getline (ss, cellS, ',');
        const uint64_t imsi = std::stoull (imsiS);
        const int ce = std::stoi (ceS);
        const double rem = std::stod (remS);
        double initial = 18000.0;
        try
          {
            const double frac = std::stod (fracS);
            if (frac > 0.0 && frac <= 1.0)
              {
                initial = rem / frac;
              }
          }
        catch (...)
          {
          }
        const double spent = std::max (0.0, initial - rem);
        all.energySpent[imsi] = spent;
        all.ceLevel[imsi] = ce;
        const uint16_t cellId = cellOf (cellS);
        if (cellId != 0)
          {
            byCell[cellId].energySpent[imsi] = spent;
            byCell[cellId].ceLevel[imsi] = ce;
          }
      }
  }

  uint32_t ce0 = 0, ce1 = 0, ce2 = 0, ceOther = 0;
  AccumulateCeCounts (all.ceLevel, ce0, ce1, ce2, ceOther);
  const double meanJ = MeanEnergy (all.energySpent);
  const double pdr =
      (g_ulOffered > 0) ? (static_cast<double> (g_ulDelivered) / static_cast<double> (g_ulOffered))
                        : 0.0;
  std::cout << "ulOffered=" << g_ulOffered << " ulDelivered=" << g_ulDelivered
            << " ulDuplicates=" << g_ulDuplicates << std::endl;
  const double meanRaMs = (all.raSuccess > 0) ? (all.raDelaySumMs / all.raSuccess) : 0.0;
  const double logPdr =
      (all.dataTx > 0) ? (static_cast<double> (all.dataRx) / static_cast<double> (all.dataTx)) : 0.0;

  std::string failureClass = "ok";
  if (g_ulOffered > 0 && g_ulDelivered == 0)
    {
      if (all.raSuccess == 0 && all.raFail > 0)
        {
          failureClass = "ra_fail";
        }
      else if (errorModel && (dataBlerFloor > 0.0 || ctrlErrorFloor > 0.0))
        {
          failureClass = "radio_fail";
        }
      else if (all.raSuccess > 0)
        {
          failureClass = "midsize_undelivered";
        }
      else
        {
          failureClass = "undelivered";
        }
    }
  else if (forceResumeNeighbor)
    {
      failureClass = retrieveResumeContext ? "neighbour_retrieve" : "neighbour_setup";
    }
  else if (pdr < 1.0 && g_ulOffered > 0)
    {
      failureClass = errorModel ? "radio_partial" : "partial_delivery";
    }

  std::ofstream kpi (kpiPath);
  kpi << "num_ue_eval,num_outdoor,num_indoor,num_deep,num_enb,enb_dist_m,cell_size_m,enb_height_m,"
         "environment,line_of_sight,ul_offered,ul_delivered,pdr,data_tx_log,data_rx_log,log_pdr,"
         "ra_success,ra_fail,mean_ra_delay_ms,mean_energy_spent_J,ce0,ce1,ce2,ce_other,wall_s,logdir,"
         "ce_level_cli,error_model,data_bler_floor,ctrl_error_floor,force_resume_neighbor,"
         "retrieve_resume_context,ciot,edt,pur,rai,failure_class\n";
  kpi << numUeEval << "," << numOutdoor << "," << numIndoor << "," << numDeep << "," << numEnb
      << "," << enbDist << "," << cellSize << "," << enbHeight << "," << environment << ","
      << (lineOfSight ? 1 : 0) << "," << g_ulOffered << "," << g_ulDelivered << ","
      << std::setprecision (8) << pdr << "," << all.dataTx << "," << all.dataRx << "," << logPdr
      << "," << all.raSuccess << "," << all.raFail << "," << meanRaMs << "," << meanJ << "," << ce0
      << "," << ce1 << "," << ce2 << "," << ceOther << "," << wallSeconds << "," << logdir << ","
      << ceLevelCli << "," << (errorModel ? 1 : 0) << "," << dataBlerFloor << "," << ctrlErrorFloor
      << "," << (forceResumeNeighbor ? 1 : 0) << "," << (retrieveResumeContext ? 1 : 0) << ","
      << (ciot ? 1 : 0) << "," << (edt ? 1 : 0) << "," << (pur ? 1 : 0) << "," << (rai ? 1 : 0)
      << "," << failureClass << "\n";
  kpi.close ();
  std::cout << "KPI_CSV=" << kpiPath << std::endl;
  std::cout << "FAILURE_CLASS=" << failureClass << std::endl;

  std::string perCellPath = kpiPath;
  const auto slash = perCellPath.find_last_of ("/\\");
  const auto dot = perCellPath.find_last_of ('.');
  if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
    {
      perCellPath = perCellPath.substr (0, dot) + "_per_cell.csv";
    }
  else
    {
      perCellPath += "_per_cell.csv";
    }
  std::ofstream pc (perCellPath);
  pc << "cell_id,num_enb,enb_dist_m,data_tx_log,data_rx_log,log_pdr,ra_success,ra_fail,"
        "mean_ra_delay_ms,mean_energy_spent_J,ce0,ce1,ce2,ce_other,num_ue_energy,logdir\n";
  for (const auto& kv : byCell)
    {
      const uint16_t cellId = kv.first;
      const CellKpiBucket& b = kv.second;
      uint32_t c0 = 0, c1 = 0, c2 = 0, co = 0;
      AccumulateCeCounts (b.ceLevel, c0, c1, c2, co);
      const double mJ = MeanEnergy (b.energySpent);
      const double mRa = (b.raSuccess > 0) ? (b.raDelaySumMs / b.raSuccess) : 0.0;
      const double lp =
          (b.dataTx > 0) ? (static_cast<double> (b.dataRx) / static_cast<double> (b.dataTx)) : 0.0;
      pc << cellId << "," << numEnb << "," << enbDist << "," << b.dataTx << "," << b.dataRx << ","
         << std::setprecision (8) << lp << "," << b.raSuccess << "," << b.raFail << "," << mRa << ","
         << mJ << "," << c0 << "," << c1 << "," << c2 << "," << co << "," << b.energySpent.size ()
         << "," << logdir << "\n";
    }
  pc.close ();
  std::cout << "KPI_PER_CELL_CSV=" << perCellPath << std::endl;
}

static void
InstallUlClient (ApplicationContainer& clientApps,
                 Ptr<Node> ue,
                 Ipv4Address remoteHostAddr,
                 uint16_t ulPort,
                 uint32_t packetsize,
                 Time sessionPeriod,
                 Time start,
                 const std::string& trafficProfile,
                 uint32_t packetsPerSession,
                 Time burstGap,
                 const std::string& appAckMode)
{
  if (trafficProfile == "multi" || trafficProfile == "burst" || appAckMode == "none")
    {
      // Session app is UL-only (non-ACK). Also used when appAckMode=none for single/periodic.
      Ptr<NbIotSessionTrafficApp> app = CreateObject<NbIotSessionTrafficApp> ();
      uint32_t pps = packetsPerSession;
      Time gap = burstGap;
      Time period = sessionPeriod;
      uint32_t maxSessions = 0;
      if (appAckMode == "none" && trafficProfile == "single")
        {
          pps = 1;
          maxSessions = 1;
        }
      else if (trafficProfile != "multi" && trafficProfile != "burst")
        {
          pps = 1;
          maxSessions = (trafficProfile == "single") ? 1 : 0;
        }
      app->Configure (InetSocketAddress (remoteHostAddr, ulPort),
                      packetsize,
                      pps,
                      gap,
                      period,
                      maxSessions);
      ue->AddApplication (app);
      app->SetStartTime (start);
      clientApps.Add (app);
    }
  else
    {
      UdpEchoClientHelper ulClient (remoteHostAddr, ulPort);
      uint32_t maxPkts = (trafficProfile == "single") ? 1 : 1000000;
      ulClient.SetAttribute ("Interval", TimeValue (sessionPeriod));
      ulClient.SetAttribute ("MaxPackets", UintegerValue (maxPkts));
      ulClient.SetAttribute ("PacketSize", UintegerValue (packetsize));
      ApplicationContainer c = ulClient.Install (ue);
      c.Get (0)->SetStartTime (start);
      c.Get (0)->TraceConnectWithoutContext ("TxWithAddresses", MakeCallback (&CountUlOffered));
      clientApps.Add (c);
    }
}

/**
 * Sample simulation script for LTE+EPC. It instantiates several eNodeBs,
 * attaches one UE per eNodeB starts a flow for each UE to and from a remote host.
 * It also starts another flow between each UE pair.
 */

int
main (int argc, char *argv[])
{
  Time simTime = Minutes(6);
  uint64_t ues_to_consider = 0;

  uint8_t worker = 0;
  int seed = 1;
  std::string simName = "test";
  double cellsize = 2500; // in meters
  int num_ues_app_a = 1;
  int num_ues_app_b = 2;
  int num_ues_app_c = 3;
  int packetsize_app_a = 49; // 32 Bytes 5G mMTC payload + 4 Bytes CoAP Header + 13 Bytes DTLS Header // UDP Header and IP Header  are added by NS-3
  int packetsize_app_b = 49;
  int packetsize_app_c = 49;
  Time packetinterval_app_a = Days(1);
  Time packetinterval_app_b = Days(1);
  Time packetinterval_app_c = Days(1);
  bool ciot = false;
  bool edt = false;
  bool pur = false;
  bool rai = false;
  bool asRai = false; // AS RAI (zero BSR after the last DRB PDU), needs rai
  Time dataInactivityTimer = Seconds (10);
  std::string trafficProfile = "periodic"; // single | periodic | multi | burst
  uint32_t packetsPerSession = 5;
  Time burstGap = MilliSeconds (100);
  Time t3324 = MilliSeconds (3500);
  Time t3412 = Days (5);
  bool errorModel = false;
  double dataBlerFloor = 0.0; // used when errorModel; default 0.2 if still 0
  double ctrlErrorFloor = 0.0; // used when errorModel; default 0.15 if still 0
  bool sparsePhyClock = false;
  double stopFactor = 3.0; // Pre/Run/Post; use 1 for sparse year-scale
  bool enableCdrx = false;
  Time cdrxCycle = MilliSeconds (256);
  Time cdrxOnDuration = MilliSeconds (10);
  Time cdrxInactivityTimer = MilliSeconds (100);
  double enbHeight = 50.0; // Winner+ HeightBasestation [m]
  double heightOutdoor = 1.5; // App A Z
  double heightIndoor = 0.0; // App B Z → indoor atten
  double heightDeepIndoor = -1.5; // App C Z → deep indoor atten
  std::string environment = "UMa"; // UMa|UMi|SMa|O2Ia|O2Ib
  bool lineOfSight = false;
  bool writeKpi = true;
  std::string kpiCsv; // empty → <logdir>KpiSummary.csv
  uint32_t numEnb = 1;
  double enbDist = 500.0; // inter-site distance for numEnb>=2 [m]
  bool forceResumeNeighbor = false; // P6.3: re-camp onto neighbour → Setup fallback
  bool retrieveResumeContext = false; // P6.4: Retrieve UE Context instead of Setup fallback
  int ceLevel = -1; // -1 auto RSRP; 0/1/2 force CE
  bool enableEdrx = true;
  bool enablePsm = true;
  Time edrxCycle = MilliSeconds (2560); // LteUeMac::PagingCycle
  Time ptw = MilliSeconds (8); // LteUeMac::PoListenDuration
  std::string appAckMode = "echo"; // echo | none
  Time appAckDelay = Seconds (0);
  Time sgiDelay = MilliSeconds (10);
  Time purAckAirDelay = MilliSeconds (4);
  Time raiReleaseDelay = MilliSeconds (10);
  // 0 = first UL is uniform in the cohort window (legacy). Non-zero pins packet 1
  // at that time, then periodic packets at +interval (e.g. 60s and 12 h).
  Time appStartTime = Seconds (0);
  // Random first-UL start must leave room for access + Connected tail before Stop.
  // Negative = auto (dataInactivityTimer + 20 s); 0 = old behaviour (whole window).
  Time startGuard = Seconds (-1);
  // Command line arguments
  CommandLine cmd (__FILE__);
  cmd.AddValue ("simTime", "Total duration of the simulation (use Days/Years for long campaigns)", simTime);
  cmd.AddValue ("simName", "Total duration of the simulation", simName);
  cmd.AddValue ("worker", "worker id when using multithreading to not confuse logging", worker);
  cmd.AddValue ("randomSeed", "randomSeed",seed);
  cmd.AddValue ("cellSize", "Per-cell disc diameter in meters (UE disc radius = cellSize/2; 50…20000)", cellsize);
  cmd.AddValue ("numEnb", "Number of eNBs (P6.1 multi-cell; default 1)", numEnb);
  cmd.AddValue ("enbDist", "Inter-site distance for numEnb>=2 [m] (default 500)", enbDist);
  cmd.AddValue ("forceResumeNeighbor",
                "P6.3: after suspend attach, re-camp each UE onto the other eNB (requires numEnb>=2)",
                forceResumeNeighbor);
  cmd.AddValue ("retrieveResumeContext",
                "P6.4: on neighbour ResumeRequest, retrieve parked AS context (vs Setup fallback)",
                retrieveResumeContext);
  cmd.AddValue ("enbHeight", "eNB antenna height for Winner+ [m] (1…300)", enbHeight);
  cmd.AddValue ("heightOutdoor", "UE height App A outdoor [m]", heightOutdoor);
  cmd.AddValue ("heightIndoor", "UE height App B indoor (0 → indoor atten) [m]", heightIndoor);
  cmd.AddValue ("heightDeepIndoor", "UE height App C deep indoor (<0 → deep atten) [m]", heightDeepIndoor);
  cmd.AddValue ("environment", "Winner+ scenario: UMa|UMi|SMa|O2Ia|O2Ib", environment);
  cmd.AddValue ("lineOfSight", "Winner+ LineOfSight flag", lineOfSight);
  cmd.AddValue ("writeKpi", "Write KpiSummary.csv after run (P3.4)", writeKpi);
  cmd.AddValue ("kpiCsv", "Optional absolute/relative path for KPI CSV (default under logdir)", kpiCsv);
  cmd.AddValue ("numUeAppA", "Outdoor UEs (App A)", num_ues_app_a);
  cmd.AddValue ("numUeAppB", "Indoor UEs (App B)", num_ues_app_b);
  cmd.AddValue ("numUeAppC", "Deep-indoor UEs (App C)", num_ues_app_c);
  cmd.AddValue ("packetSizeAppA", "UL payload bytes for App A (IP/UDP added by ns-3)", packetsize_app_a);
  cmd.AddValue ("packetSizeAppB", "UL payload bytes for App B", packetsize_app_b);
  cmd.AddValue ("packetSizeAppC", "UL payload bytes for App C", packetsize_app_c);
  cmd.AddValue ("packetIntervalAppA", "IAT / session period for App A (e.g. 1d, 1yr)", packetinterval_app_a);
  cmd.AddValue ("packetIntervalAppB", "IAT for App B", packetinterval_app_b);
  cmd.AddValue ("packetIntervalAppC", "IAT for App C", packetinterval_app_c);
  cmd.AddValue ("trafficProfile", "UL profile: single|periodic|multi|burst", trafficProfile);
  cmd.AddValue ("packetsPerSession", "Packets per wake for multi/burst", packetsPerSession);
  cmd.AddValue ("burstGap", "Inter-packet gap inside a multi/burst session", burstGap);
  cmd.AddValue ("t3324", "NAS T3324 active time (0…186min)", t3324);
  cmd.AddValue ("t3412", "NAS T3412 / PSM cycle (0…413d)", t3412);
  cmd.AddValue ("errorModel", "Enable LteSpectrumPhy ctrl/data error models (+ NB BLER floors)", errorModel);
  cmd.AddValue ("dataBlerFloor", "Min TB BLER when errorModel (0…1; default 0.2 if errorModel)", dataBlerFloor);
  cmd.AddValue ("ctrlErrorFloor", "Min ctrl error rate when errorModel (0…1; default 0.15)", ctrlErrorFloor);
  cmd.AddValue ("sparsePhyClock", "Pause 1ms PHY ticks in PSM/eDRX (needed for year-scale)", sparsePhyClock);
  cmd.AddValue ("stopFactor", "Simulator::Stop = stopFactor*simTime (default 3)", stopFactor);
  cmd.AddValue ("dataInactivityTimer",
                "Connected-mode data inactivity before RRC suspend (0=suspend at once after EDT/Resume; default 10s)",
                dataInactivityTimer);
  cmd.AddValue ("enableCdrx",
                "P2.5: enable connected DRX energy duty-cycle (TS 36.321 §5.7)",
                enableCdrx);
  cmd.AddValue ("cdrxCycle", "cDRX cycle (256ms…9216ms)", cdrxCycle);
  cmd.AddValue ("cdrxOnDuration", "cDRX On Duration (1ms…320ms)", cdrxOnDuration);
  cmd.AddValue ("cdrxInactivityTimer", "cDRX inactivity before DRX (1ms…10s)", cdrxInactivityTimer);
  cmd.AddValue ("ciot", "Cellular IoT Optimization",ciot);
  cmd.AddValue ("edt", "Early Data Transmission",edt);
  cmd.AddValue ("pur", "Preconfigured Uplink Resource (TS 36.331 §5.3.3.1c)", pur);
  cmd.AddValue ("rai", "Release Assistance Indication (early suspend after UL)", rai);
  cmd.AddValue ("asRai", "AS RAI via zero BSR after DRB data (TS 36.321 Rel-14); requires rai", asRai);
  cmd.AddValue ("ceLevel", "Force CE level: -1=auto RSRP, 0/1/2=force CE0/CE1/CE2", ceLevel);
  cmd.AddValue ("enableEdrx", "Enable UE eDRX sleep path (LteUeRrc::eDRX)", enableEdrx);
  cmd.AddValue ("enablePsm", "Enable UE PSM sleep path (LteUeRrc::PSM)", enablePsm);
  cmd.AddValue ("edrxCycle", "eDRX / paging cycle (LteUeMac::PagingCycle)", edrxCycle);
  cmd.AddValue ("ptw", "PO listen / PTW-scale duration (LteUeMac::PoListenDuration)", ptw);
  cmd.AddValue ("appAckMode", "Application ACK: echo (wait for server reply) | none (UL-only)",
                appAckMode);
  cmd.AddValue ("appAckDelay", "App-server processing delay before echo reply", appAckDelay);
  cmd.AddValue ("sgiDelay", "PGW↔app-server P2P delay", sgiDelay);
  cmd.AddValue ("purAckAirDelay", "PUR ACK air delay (LteEnbRrc::PurAckAirDelay)", purAckAirDelay);
  cmd.AddValue ("raiReleaseDelay", "RAI suspend delay (LteEnbRrc::RaiReleaseDelay)", raiReleaseDelay);
  cmd.AddValue ("appStartTime",
                "First UL packet time. 0 = random in the cohort window; e.g. 60s then +interval",
                appStartTime);
  cmd.AddValue ("startGuard",
                "Single-window runs: latest random start = simTime - startGuard "
                "(negative = auto: dataInactivityTimer + 20 s; 0 = whole window)",
                startGuard);
  cmd.Parse (argc, argv);
  ConfigStore inputConfig;
  inputConfig.ConfigureDefaults ();

  // parse again so you can override default values from the command line

  // NB-IoT carrier is 1 PRB; set before helper construction (CcHelper default UlBandwidth is 25).
  Config::SetDefault ("ns3::CcHelper::UlBandwidth", UintegerValue (1));
  Config::SetDefault ("ns3::CcHelper::DlBandwidth", UintegerValue (1));
  Config::SetDefault ("ns3::LteHelper::UseIdealRrc", BooleanValue (false));

  Ptr<LteHelper> lteHelper = CreateObject<LteHelper> ();
  Ptr<PointToPointEpcHelper> epcHelper = CreateObject<PointToPointEpcHelper> ();
  lteHelper->SetEpcHelper (epcHelper);
  lteHelper->EnableRrcLogging ();
  lteHelper->SetEnbAntennaModelType ("ns3::IsotropicAntennaModel");
  lteHelper->SetUeAntennaModelType ("ns3::IsotropicAntennaModel");
  if (cellsize < 50.0 || cellsize > 20000.0)
    {
      NS_FATAL_ERROR ("cellSize must be in [50, 20000] meters, got " << cellsize);
    }
  if (numEnb < 1 || numEnb > 16)
    {
      NS_FATAL_ERROR ("numEnb must be in [1, 16], got " << numEnb);
    }
  if (numEnb >= 2 && (enbDist < 50.0 || enbDist > 50000.0))
    {
      NS_FATAL_ERROR ("enbDist must be in [50, 50000] meters when numEnb>=2, got " << enbDist);
    }
  if (forceResumeNeighbor && numEnb < 2)
    {
      NS_FATAL_ERROR ("forceResumeNeighbor requires numEnb>=2");
    }
  if (enbHeight < 1.0 || enbHeight > 300.0)
    {
      NS_FATAL_ERROR ("enbHeight must be in [1, 300] meters, got " << enbHeight);
    }
  const WinnerPlusEnvironmentType winnerEnv = ParseWinnerEnvironment (environment);
  lteHelper->SetAttribute ("PathlossModel", StringValue ("ns3::WinnerPlusPropagationLossModel"));
  lteHelper->SetPathlossModelAttribute ("HeightBasestation", DoubleValue (enbHeight));
  lteHelper->SetPathlossModelAttribute ("Environment", EnumValue (winnerEnv));
  lteHelper->SetPathlossModelAttribute ("LineOfSight", BooleanValue (lineOfSight));
  Config::SetDefault ("ns3::LteSpectrumPhy::CtrlErrorModelEnabled", BooleanValue (errorModel));
  Config::SetDefault ("ns3::LteSpectrumPhy::DataErrorModelEnabled", BooleanValue (errorModel));
  if (errorModel)
    {
      // Winner+/MIESM often yields ~0 BLER; floors make RA retries + TB losses measurable (P4.1).
      if (dataBlerFloor <= 0.0)
        {
          dataBlerFloor = 0.2;
        }
      if (ctrlErrorFloor <= 0.0)
        {
          ctrlErrorFloor = 0.15;
        }
    }
  Config::SetDefault ("ns3::LteSpectrumPhy::NbIotDataBlerFloor", DoubleValue (dataBlerFloor));
  Config::SetDefault ("ns3::LteSpectrumPhy::NbIotCtrlErrorFloor", DoubleValue (ctrlErrorFloor));
  std::cout << "linkError errorModel=" << errorModel << " dataBlerFloor=" << dataBlerFloor
            << " ctrlErrorFloor=" << ctrlErrorFloor << std::endl;
  Config::SetDefault ("ns3::LteEnbRrc::DataInactivityTimer", TimeValue (dataInactivityTimer));
  Config::SetDefault ("ns3::LteUeRrc::T3324", TimeValue (t3324));
  Config::SetDefault ("ns3::LteUeRrc::T3412", TimeValue (t3412));
  Config::SetDefault ("ns3::LteEnbPhy::SparseClockEnabled", BooleanValue (sparsePhyClock));
  Config::SetDefault ("ns3::LteUeRrc::EnableCdrx", BooleanValue (enableCdrx));
  Config::SetDefault ("ns3::LteUeRrc::CdrxCycle", TimeValue (cdrxCycle));
  Config::SetDefault ("ns3::LteUeRrc::CdrxOnDuration", TimeValue (cdrxOnDuration));
  Config::SetDefault ("ns3::LteUeRrc::CdrxInactivityTimer", TimeValue (cdrxInactivityTimer));
  Config::SetDefault ("ns3::LteEnbRrc::EnablePur", BooleanValue (pur));
  Config::SetDefault ("ns3::LteEnbRrc::EnableRai", BooleanValue (rai));
  Config::SetDefault ("ns3::LteEnbRrc::EnableResumeContextRetrieve", BooleanValue (retrieveResumeContext));
  Config::SetDefault ("ns3::LteUeRrc::EnablePur", BooleanValue (pur));
  Config::SetDefault ("ns3::LteUeRrc::EnableRai", BooleanValue (rai));
  Config::SetDefault ("ns3::LteUeMac::EnableAsRai", BooleanValue (rai && asRai));
  Config::SetDefault ("ns3::LteUeRrc::eDRX", BooleanValue (enableEdrx));
  Config::SetDefault ("ns3::LteUeRrc::PSM", BooleanValue (enablePsm));
  Config::SetDefault ("ns3::LteUeMac::PagingCycle", TimeValue (edrxCycle));
  Config::SetDefault ("ns3::LteUeMac::PoListenDuration", TimeValue (ptw));
  Config::SetDefault ("ns3::LteUeMac::ForcedCeLevel", IntegerValue (ceLevel));
  // A forced CE level applies to the whole session, not only to random access.
  Config::SetDefault ("ns3::LteEnbMac::NbCeLinkFromAccess", BooleanValue (ceLevel >= 0));
  Config::SetDefault ("ns3::LteEnbRrc::PurAckAirDelay", TimeValue (purAckAirDelay));
  Config::SetDefault ("ns3::LteEnbRrc::RaiReleaseDelay", TimeValue (raiReleaseDelay));
  if (ceLevel < -1 || ceLevel > 2)
    {
      NS_FATAL_ERROR ("ceLevel must be -1 (auto) or 0/1/2, got " << ceLevel);
    }
  if (ptw >= edrxCycle)
    {
      NS_FATAL_ERROR ("ptw (PoListenDuration) must be shorter than edrxCycle (PagingCycle)");
    }
  if (appAckMode != "echo" && appAckMode != "none")
    {
      NS_FATAL_ERROR ("appAckMode must be echo|none, got " << appAckMode);
    }
  if (cdrxOnDuration >= cdrxCycle)
    {
      NS_FATAL_ERROR ("cdrxOnDuration must be shorter than cdrxCycle");
    }

  if (trafficProfile != "single" && trafficProfile != "periodic" && trafficProfile != "multi"
      && trafficProfile != "burst")
    {
      NS_FATAL_ERROR ("trafficProfile must be single|periodic|multi|burst, got " << trafficProfile);
    }
  if (trafficProfile == "burst")
    {
      // Default multi gap is 100 ms; burst uses a tighter cluster unless overridden.
      if (burstGap == MilliSeconds (100))
        {
          burstGap = MilliSeconds (20);
        }
    }


  // Calculate UES to consider
  ues_to_consider = num_ues_app_a + num_ues_app_b + num_ues_app_c;
  // stopFactor<=1: single evaluation window (Pre/Run/Post collapsed) so year-scale KPIs work.
  const bool singleWindow = (stopFactor <= 1.0 + 1e-12);
  const uint32_t nCohorts = singleWindow ? 1u : 3u;
  std::cout << "env cellSize=" << cellsize << "m numEnb=" << numEnb << " enbDist=" << enbDist
            << "m forceResumeNeighbor=" << forceResumeNeighbor << " enbHeight=" << enbHeight
            << "m environment=" << environment << " los=" << lineOfSight
            << " outdoor/indoor/deep=" << num_ues_app_a << "/" << num_ues_app_b << "/"
            << num_ues_app_c << " cohorts=" << nCohorts << " ciot=" << ciot << " edt=" << edt
            << " pur=" << pur << " rai=" << rai << " appStartTime=";
  if (appStartTime.IsZero ())
    {
      std::cout << "random" << std::endl;
    }
  else
    {
      std::cout << appStartTime.GetSeconds () << "s" << std::endl;
    }

  Ptr<Node> pgw = epcHelper->GetPgwNode ();
   // Create a single RemoteHost
  NodeContainer remoteHostContainer;
  remoteHostContainer.Create (1);
  Ptr<Node> remoteHost = remoteHostContainer.Get (0);
  InternetStackHelper internet;
  internet.Install (remoteHostContainer);

  // Create the Internet
  PointToPointHelper p2ph;
  p2ph.SetDeviceAttribute ("DataRate", DataRateValue (DataRate ("100Gb/s")));
  p2ph.SetDeviceAttribute ("Mtu", UintegerValue (1500));
  p2ph.SetChannelAttribute ("Delay", TimeValue (sgiDelay));
  NetDeviceContainer internetDevices = p2ph.Install (pgw, remoteHost);
  Ipv4AddressHelper ipv4h;
  ipv4h.SetBase ("1.0.0.0", "255.0.0.0");
  Ipv4InterfaceContainer internetIpIfaces = ipv4h.Assign (internetDevices);
  // interface 0 is localhost, 1 is the p2p device
  Ipv4Address remoteHostAddr = internetIpIfaces.GetAddress (1);

  Ipv4StaticRoutingHelper ipv4RoutingHelper;
  Ptr<Ipv4StaticRouting> remoteHostStaticRouting = ipv4RoutingHelper.GetStaticRouting (remoteHost->GetObject<Ipv4> ());
  remoteHostStaticRouting->AddNetworkRouteTo (Ipv4Address ("7.0.0.0"), Ipv4Mask ("255.0.0.0"), 1);

  NodeContainer enbNodes;
  enbNodes.Create (numEnb);
  // Install Mobility Model — 1 eNB at cell centre; N eNBs along x with spacing enbDist.
  Ptr<ListPositionAllocator> positionAlloc = CreateObject<ListPositionAllocator> ();
  if (numEnb == 1)
    {
      positionAlloc->Add (Vector (cellsize / 2.0, cellsize / 2.0, enbHeight));
    }
  else
    {
      for (uint32_t e = 0; e < numEnb; ++e)
        {
          positionAlloc->Add (Vector (static_cast<double> (e) * enbDist, 0.0, enbHeight));
        }
    }

  MobilityHelper mobilityEnb;
  mobilityEnb.SetMobilityModel("ns3::ConstantPositionMobilityModel");
  mobilityEnb.SetPositionAllocator(positionAlloc);
  mobilityEnb.Install(enbNodes);



  /*
  Default (stopFactor=3): Pre / Run / Post windows of length simTime; only the middle cohort
  is logged for KPIs. With stopFactor<=1 (year-scale), a single cohort is used and logged.
  App A = outdoor, App B = indoor (Winner+ Z atten), App C = deep indoor.
  Multi-cell (numEnb>=2): UEs are placed in per-eNB discs and suspend-attached to the closest eNB.
  */
  NodeContainer ueNodes;
  ueNodes.Create (ues_to_consider * nCohorts);
  Ptr<ListPositionAllocator> positionAllocUe = CreateObject<ListPositionAllocator> ();

  auto addDiscUes = [&] (double cx, double cy, double z, uint32_t n) {
    ObjectFactory pos;
    pos.SetTypeId ("ns3::UniformDiscPositionAllocator");
    pos.Set ("X", StringValue (std::to_string (cx)));
    pos.Set ("Y", StringValue (std::to_string (cy)));
    pos.Set ("Z", DoubleValue (z));
    pos.Set ("rho", DoubleValue (cellsize / 2.0));
    Ptr<PositionAllocator> alloc = pos.Create ()->GetObject<PositionAllocator> ();
    for (uint32_t i = 0; i < n; ++i)
      {
        positionAllocUe->Add (alloc->GetNext ());
      }
  };

  for (uint32_t j = 0; j < nCohorts; j++)
    {
      if (numEnb == 1)
        {
          const double cx = cellsize / 2.0;
          const double cy = cellsize / 2.0;
          addDiscUes (cx, cy, heightOutdoor, num_ues_app_a);
          addDiscUes (cx, cy, heightIndoor, num_ues_app_b);
          addDiscUes (cx, cy, heightDeepIndoor, num_ues_app_c);
        }
      else
        {
          // Round-robin UEs across eNB discs so each cell gets traffic.
          for (uint32_t i = 0; i < static_cast<uint32_t> (num_ues_app_a); ++i)
            {
              const uint32_t e = i % numEnb;
              addDiscUes (static_cast<double> (e) * enbDist, 0.0, heightOutdoor, 1);
            }
          for (uint32_t i = 0; i < static_cast<uint32_t> (num_ues_app_b); ++i)
            {
              const uint32_t e = i % numEnb;
              addDiscUes (static_cast<double> (e) * enbDist, 0.0, heightIndoor, 1);
            }
          for (uint32_t i = 0; i < static_cast<uint32_t> (num_ues_app_c); ++i)
            {
              const uint32_t e = i % numEnb;
              addDiscUes (static_cast<double> (e) * enbDist, 0.0, heightDeepIndoor, 1);
            }
        }
    }
  
  MobilityHelper mobilityUe;
  mobilityUe.SetMobilityModel ("ns3::ConstantPositionMobilityModel");
  mobilityUe.SetPositionAllocator(positionAllocUe);
  mobilityUe.Install (ueNodes);



  // Install LTE Devices to the nodes
  NetDeviceContainer enbLteDevs = lteHelper->InstallEnbDevice (enbNodes);
  NetDeviceContainer ueLteDevs = lteHelper->InstallUeDevice (ueNodes);

  auto applySpectrumErrorAttrs = [&] (Ptr<LteSpectrumPhy> phy) {
    if (!phy)
      {
        return;
      }
    phy->SetAttribute ("CtrlErrorModelEnabled", BooleanValue (errorModel));
    phy->SetAttribute ("DataErrorModelEnabled", BooleanValue (errorModel));
    phy->SetAttribute ("NbIotDataBlerFloor", DoubleValue (dataBlerFloor));
    phy->SetAttribute ("NbIotCtrlErrorFloor", DoubleValue (ctrlErrorFloor));
  };
  for (uint32_t i = 0; i < enbLteDevs.GetN (); ++i)
    {
      Ptr<LteEnbPhy> phy = enbLteDevs.Get (i)->GetObject<LteEnbNetDevice> ()->GetPhy ();
      applySpectrumErrorAttrs (phy->GetDlSpectrumPhy ());
      applySpectrumErrorAttrs (phy->GetUlSpectrumPhy ());
    }
  for (uint32_t i = 0; i < ueLteDevs.GetN (); ++i)
    {
      Ptr<LteUePhy> phy = ueLteDevs.Get (i)->GetObject<LteUeNetDevice> ()->GetPhy ();
      applySpectrumErrorAttrs (phy->GetDlSpectrumPhy ());
      applySpectrumErrorAttrs (phy->GetUlSpectrumPhy ());
    }

  // Sparse PHY clock on every eNB; UEs bind to serving eNB after suspend attach.
  std::vector<Ptr<LteEnbPhy>> enbPhys;
  for (uint32_t e = 0; e < enbLteDevs.GetN (); ++e)
    {
      Ptr<LteEnbNetDevice> enbDev = enbLteDevs.Get (e)->GetObject<LteEnbNetDevice> ();
      Ptr<LteEnbPhy> phy = enbDev->GetPhy ();
      enbPhys.push_back (phy);
      if (sparsePhyClock)
        {
          Ptr<LteEnbRrc> enbRrcSparse = enbDev->GetRrc ();
          phy->SetSparseClockEnabled (true);
          phy->SetSparseClockRunningCallback (
              MakeCallback (&LteEnbRrc::NotifySparsePhyClockRunning, enbRrcSparse));
        }
    }

  // Install the IP stack on the UEs
  internet.Install (ueNodes);
  Ipv4InterfaceContainer ueIpIface;
  ueIpIface = epcHelper->AssignUeIpv4Address (NetDeviceContainer (ueLteDevs));
  // Assign IP address to UEs, and install applications
  for (uint32_t u = 0; u < ueNodes.GetN (); ++u)
    {
      Ptr<Node> ueNode = ueNodes.Get (u);
      // Set the default gateway for the UE
      Ptr<Ipv4StaticRouting> ueStaticRouting = ipv4RoutingHelper.GetStaticRouting (ueNode->GetObject<Ipv4> ());
      ueStaticRouting->SetDefaultRoute (epcHelper->GetUeDefaultGatewayAddress (), 1);
    }
  RngSeedManager::SetSeed (seed);
  Ptr<UniformRandomVariable> RaUeUniformVariable = CreateObject<UniformRandomVariable> ();


  // Install and start applications on UEs and remote host
  uint16_t ulPort = 2000;
  ApplicationContainer clientApps;
  ApplicationContainer serverApps;
  const double tWin = std::max (0.05, simTime.GetSeconds ());

  for (uint32_t cohort = 0; cohort < nCohorts; ++cohort)
    {
      const bool evalCohort = singleWindow || (cohort == 1);
      const double tLo = singleWindow ? 0.05 : (cohort * tWin);
      double tHi = singleWindow ? tWin : ((cohort + 1) * tWin);
      if (singleWindow)
        {
          const double guard = startGuard.IsNegative ()
                                   ? (dataInactivityTimer + Seconds (20)).GetSeconds ()
                                   : startGuard.GetSeconds ();
          // keep at least 1 s of window for the random start
          tHi = std::max (tLo + 1.0, tWin - guard);
        }
      for (uint32_t local = 0; local < ues_to_consider; ++local)
        {
          const uint32_t i = cohort * ues_to_consider + local;
          Time access;
          if (appStartTime.IsZero ())
            {
              access = Seconds (RaUeUniformVariable->GetValue (tLo, std::max (tLo + 1e-9, tHi)));
            }
          else
            {
              access = appStartTime + MilliSeconds (local);
              if (access >= simTime * stopFactor)
                {
                  NS_FATAL_ERROR ("appStartTime=" << appStartTime.GetSeconds ()
                                                  << "s is not before Simulator::Stop");
                }
            }
          lteHelper->AttachSuspendedToClosestEnb (ueLteDevs.Get (i), enbLteDevs);

          Ptr<LteUeNetDevice> ueLteDevice = ueLteDevs.Get (i)->GetObject<LteUeNetDevice> ();
          Ptr<LteUeRrc> ueRrc = ueLteDevice->GetRrc ();
          if (evalCohort)
            {
              ueRrc->EnableLogging ();
            }
          ueRrc->SetAttribute ("CIoT-Opt", BooleanValue (ciot));
          ueRrc->SetAttribute ("EDT", BooleanValue (edt));
          ueRrc->SetAttribute ("EnablePur", BooleanValue (pur));
          ueRrc->SetAttribute ("EnableRai", BooleanValue (rai));
          if (sparsePhyClock)
            {
              // Closest eNB matches AttachSuspendedToClosestEnb; TargetEnb is set at t=20ms.
              Vector uepos = ueNodes.Get (i)->GetObject<MobilityModel> ()->GetPosition ();
              double best = std::numeric_limits<double>::infinity ();
              Ptr<LteEnbPhy> servePhy;
              for (uint32_t e = 0; e < enbLteDevs.GetN (); ++e)
                {
                  Vector enbpos =
                      enbNodes.Get (e)->GetObject<MobilityModel> ()->GetPosition ();
                  const double d = CalculateDistance (uepos, enbpos);
                  if (d < best)
                    {
                      best = d;
                      servePhy = enbPhys[e];
                    }
                }
              if (servePhy)
                {
                  ueRrc->EnableSparsePhyClock (servePhy);
                }
            }

          ++ulPort;
          // Bind the server before the first UL when start time is pinned.
          const Time serverStart = appStartTime.IsZero () ? access : Seconds (0);
          if (appAckMode == "echo")
            {
              Ptr<NbIotDelayedEchoServer> echo = CreateObject<NbIotDelayedEchoServer> ();
              echo->Configure (ulPort, appAckDelay);
              remoteHost->AddApplication (echo);
              echo->SetStartTime (serverStart);
              serverApps.Add (echo);
            }
          else
            {
              PacketSinkHelper sink ("ns3::UdpSocketFactory",
                                     InetSocketAddress (Ipv4Address::GetAny (), ulPort));
              ApplicationContainer sunk = sink.Install (remoteHost);
              sunk.Get (0)->SetStartTime (serverStart);
              sunk.Get (0)->TraceConnectWithoutContext ("Rx", MakeCallback (&CountUlDelivered));
              serverApps.Add (sunk);
            }

          uint32_t packetsize = packetsize_app_c;
          Time interval = packetinterval_app_c;
          if (local < static_cast<uint32_t> (num_ues_app_a))
            {
              packetsize = packetsize_app_a;
              interval = packetinterval_app_a;
            }
          else if (local < static_cast<uint32_t> (num_ues_app_a + num_ues_app_b))
            {
              packetsize = packetsize_app_b;
              interval = packetinterval_app_b;
            }
          InstallUlClient (clientApps, ueNodes.Get (i), remoteHostAddr, ulPort, packetsize, interval,
                           access, trafficProfile, packetsPerSession, burstGap, appAckMode);
        }
    }

  // P6.3/P6.4: after suspend attach completes (~20 ms), re-camp onto the other eNB.
  // Default: AS context stays on the home cell → neighbour ResumeRequest uses Setup fallback.
  // With retrieveResumeContext: neighbour pulls parked context and resumes.
  if (forceResumeNeighbor)
    {
      for (uint32_t i = 0; i < ueLteDevs.GetN (); ++i)
        {
          const uint32_t home = i % numEnb;
          const uint32_t other = (home + 1) % numEnb;
          Simulator::Schedule (MilliSeconds (100), &LteHelper::ForceCampSuspendedOnEnb, lteHelper,
                               ueLteDevs.Get (i), enbLteDevs.Get (other));
        }
    }

  auto start = std::chrono::system_clock::now(); 
  std::time_t start_time = std::chrono::system_clock::to_time_t(start);
  std::cout << "started computation at " << std::ctime(&start_time);
     std::string logdir = "logs/";
  std::string makedir = "mkdir -p ";
  std::string techdir = makedir;

  techdir += logdir;
  int z = std::system(techdir.c_str());
  std::cout << z;
  techdir += "/";
  techdir += simName;
  techdir += "/";
  z = std::system(techdir.c_str());
  std::cout << z;
  logdir += simName;
  logdir += "/";
  logdir += std::to_string(ueNodes.GetN());
  logdir += "_";
  logdir += std::to_string(simTime.GetInteger());
  logdir += "_";
  logdir += std::to_string(ciot);
  logdir += "_";
  logdir += std::to_string(edt);
  logdir += "_";
  logdir += std::to_string(pur);
  logdir += "_";
  logdir += std::to_string(rai);
  
  std::string top_dirmakedir = makedir+logdir; 
  int a = std::system(top_dirmakedir.c_str());
  std::cout << a << std::endl;
  logdir += "/";
  
  auto tm = *std::localtime(&start_time);
  std::stringstream ss;
  ss << std::put_time(&tm, "%d_%m_%Y_%H_%M_%S");
  logdir += ss.str();
  logdir += "_";
  logdir += std::to_string(worker);
  logdir += "_";
  logdir += std::to_string(seed);
  logdir += "_";  

  for (uint16_t i = 0; i < ueNodes.GetN(); i++){

    Ptr<LteUeNetDevice> ueLteDevice = ueLteDevs.Get(i)->GetObject<LteUeNetDevice> ();
    Ptr<LteUeRrc> ueRrc = ueLteDevice->GetRrc();
    Ptr<LteUeMac> ueMac = ueLteDevice->GetMac();
    ueRrc->SetLogDir(logdir); // Will be changed to real ns3 traces later on. For now this logging is easier
    ueMac->SetLogDir(logdir); // Will be changed to real ns3 traces later on. For now this logging is easier

      }
  for (uint32_t e = 0; e < enbLteDevs.GetN (); ++e)
    {
      Ptr<LteEnbNetDevice> enbLteDevice = enbLteDevs.Get (e)->GetObject<LteEnbNetDevice> ();
      enbLteDevice->GetRrc ()->SetLogDir (logdir);
    }
  
  
  //lteHelper->EnableTraces ();
  // Uncomment to enable PCAP tracing
  //p2ph.EnablePcapAll("lena-simple-epc");

  // P3: re-assert sparse sleep after Object::Initialize() kickoff events at t=0.
  if (sparsePhyClock)
    {
      for (uint32_t u = 0; u < ueLteDevs.GetN (); ++u)
        {
          Ptr<LteUeNetDevice> ueDev = ueLteDevs.Get (u)->GetObject<LteUeNetDevice> ();
          Ptr<LteUeRrc> ueRrc = ueDev->GetRrc ();
          Vector uepos = ueNodes.Get (u)->GetObject<MobilityModel> ()->GetPosition ();
          double best = std::numeric_limits<double>::infinity ();
          Ptr<LteEnbPhy> servePhy;
          for (uint32_t e = 0; e < enbLteDevs.GetN (); ++e)
            {
              Vector enbpos = enbNodes.Get (e)->GetObject<MobilityModel> ()->GetPosition ();
              const double d = CalculateDistance (uepos, enbpos);
              if (d < best)
                {
                  best = d;
                  servePhy = enbPhys[e];
                }
            }
          if (servePhy)
            {
              ueRrc->EnableSparsePhyClock (servePhy);
            }
        }
    }

  Simulator::Stop (simTime * stopFactor); // default 3× for Pre/Run/Post; year-scale often uses 1
  Simulator::Run ();
  auto end = std::chrono::system_clock::now();
  std::chrono::duration<double> elapsed_seconds = end-start;
  std::time_t end_time = std::chrono::system_clock::to_time_t(end);
  std::cout << "finished computation at " << std::ctime(&end_time)
              << "elapsed time: " << elapsed_seconds.count() << "s\n";

  // Session-app UL offers are not on UdpEchoClient traces — fold them in here.
  for (uint32_t a = 0; a < clientApps.GetN (); ++a)
    {
      Ptr<NbIotSessionTrafficApp> sess = DynamicCast<NbIotSessionTrafficApp> (clientApps.Get (a));
      if (sess)
        {
          g_ulOffered += sess->GetTotalSent ();
        }
    }

  Simulator::Destroy (); // UE DoDispose writes Energy.log / EnergyByState.csv

  if (writeKpi)
    {
      const std::string kpiPath = kpiCsv.empty () ? (logdir + "KpiSummary.csv") : kpiCsv;
      WriteKpiSummary (logdir, kpiPath, static_cast<uint32_t> (ues_to_consider), cellsize, enbHeight,
                       environment, lineOfSight, static_cast<uint32_t> (num_ues_app_a),
                       static_cast<uint32_t> (num_ues_app_b), static_cast<uint32_t> (num_ues_app_c),
                       elapsed_seconds.count (), numEnb, (numEnb >= 2 ? enbDist : 0.0), ceLevel,
                       errorModel, dataBlerFloor, ctrlErrorFloor, forceResumeNeighbor,
                       retrieveResumeContext, ciot, edt, pur, rai);
    }
  return 0;
}

