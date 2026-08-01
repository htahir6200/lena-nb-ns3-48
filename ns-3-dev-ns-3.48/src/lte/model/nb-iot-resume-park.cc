/* -*- Mode: C++; c-file-style: "gnu"; indent-tabs-mode:nil; -*- */
#include "nb-iot-resume-park.h"
#include "lte-enb-rrc.h"
#include <ns3/abort.h>

namespace ns3 {

NbIotResumePark&
NbIotResumePark::Get ()
{
  static NbIotResumePark instance;
  return instance;
}

void
NbIotResumePark::RegisterEnbRrc (Ptr<LteEnbRrc> rrc)
{
  for (const auto& e : m_enbs)
    {
      if (e == rrc)
        {
          return;
        }
    }
  m_enbs.push_back (rrc);
}

Ptr<LteEnbRrc>
NbIotResumePark::FindOwner (uint64_t resumeId) const
{
  for (const auto& e : m_enbs)
    {
      if (e && e->HasResumedUe (resumeId))
        {
          return e;
        }
    }
  return nullptr;
}

uint64_t
NbIotResumePark::LookupImsi (uint64_t resumeId) const
{
  Ptr<LteEnbRrc> owner = FindOwner (resumeId);
  if (!owner)
    {
      return 0;
    }
  return owner->PeekImsiForResumeId (resumeId);
}

uint64_t
NbIotResumePark::AllocateResumeId ()
{
  const uint64_t maxId = (uint64_t (1) << 40) - 1;
  NS_ABORT_MSG_IF (m_nextResumeId >= maxId, "NB-IoT resumeIdentity space exhausted");
  return m_nextResumeId++;
}

} // namespace ns3
