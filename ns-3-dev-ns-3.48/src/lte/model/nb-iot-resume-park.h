/* -*- Mode: C++; c-file-style: "gnu"; indent-tabs-mode:nil; -*- */
/*
 * P6.3: registry of NB-IoT eNB RRCs for inter-cell resume handling
 * (owner lookup + IMSI for Setup fallback when context is not local).
 */
#ifndef NB_IOT_RESUME_PARK_H
#define NB_IOT_RESUME_PARK_H

#include "ns3/ptr.h"
#include <cstdint>
#include <vector>

namespace ns3 {

class LteEnbRrc;

/**
 * Tracks NB-IoT eNB RRC instances so a neighbour cell can look up which
 * eNB owns a resumeIdentity (simplified Retrieve UE Context discovery).
 * Also allocates globally unique resume IDs (per-eNB counters collide).
 */
class NbIotResumePark
{
public:
  static NbIotResumePark& Get ();

  void RegisterEnbRrc (Ptr<LteEnbRrc> rrc);
  Ptr<LteEnbRrc> FindOwner (uint64_t resumeId) const;
  uint64_t LookupImsi (uint64_t resumeId) const;

  /** Globally unique resumeIdentity allocator (40-bit space). */
  uint64_t AllocateResumeId ();

private:
  NbIotResumePark () = default;
  std::vector<Ptr<LteEnbRrc>> m_enbs;
  uint64_t m_nextResumeId = 1;
};

} // namespace ns3

#endif /* NB_IOT_RESUME_PARK_H */
