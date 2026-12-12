/*
 * NB-IoT AS release assistance (TS 36.321 Rel-14, BSR-based RAI) helper tag.
 *
 * Set by RLC AM on the data PDU that empties a DRB's transmission and retransmission
 * buffers. The UE MAC turns it into a zero Buffer Status Report (index 0) when AS RAI
 * is enabled; the eNB MAC treats a zero BSR as "no further UL/DL data expected".
 */
#ifndef NB_IOT_RAI_TAG_H
#define NB_IOT_RAI_TAG_H

#include "ns3/packet.h"
#include "ns3/tag.h"

namespace ns3
{

/**
 * Zero-size packet tag marking the last pending RLC PDU of a data radio bearer.
 */
class NbIotLastDrbPduTag : public Tag
{
  public:
    /**
     * Get the type ID.
     * @return the object TypeId
     */
    static TypeId GetTypeId()
    {
        static TypeId tid = TypeId("ns3::NbIotLastDrbPduTag")
                                .SetParent<Tag>()
                                .SetGroupName("Lte")
                                .AddConstructor<NbIotLastDrbPduTag>();
        return tid;
    }

    TypeId GetInstanceTypeId() const override
    {
        return GetTypeId();
    }

    uint32_t GetSerializedSize() const override
    {
        return 0;
    }

    void Serialize(TagBuffer) const override
    {
    }

    void Deserialize(TagBuffer) override
    {
    }

    void Print(std::ostream& os) const override
    {
        os << "lastDrbPdu";
    }
};

/**
 * Zero-size byte tag set by the application on an UL SDU that is not the last one of its
 * session. Release assistance (NAS or AS RAI) may only be indicated when no further UL data
 * is expected (TS 24.301, TS 36.321 5.4.5), which an empty buffer alone does not imply when
 * the next packet of a burst is still in the application.
 */
class NbIotMoreDataTag : public Tag
{
  public:
    /**
     * Get the type ID.
     * @return the object TypeId
     */
    static TypeId GetTypeId()
    {
        static TypeId tid = TypeId("ns3::NbIotMoreDataTag")
                                .SetParent<Tag>()
                                .SetGroupName("Lte")
                                .AddConstructor<NbIotMoreDataTag>();
        return tid;
    }

    TypeId GetInstanceTypeId() const override
    {
        return GetTypeId();
    }

    uint32_t GetSerializedSize() const override
    {
        return 0;
    }

    void Serialize(TagBuffer) const override
    {
    }

    void Deserialize(TagBuffer) override
    {
    }

    void Print(std::ostream& os) const override
    {
        os << "moreData";
    }
};

/**
 * @param p packet (may be null)
 * @return true if any byte of p carries an NbIotMoreDataTag
 */
inline bool
NbIotHasMoreDataTag(Ptr<const Packet> p)
{
    if (!p)
    {
        return false;
    }
    ByteTagIterator it = p->GetByteTagIterator();
    while (it.HasNext())
    {
        if (it.Next().GetTypeId() == NbIotMoreDataTag::GetTypeId())
        {
            return true;
        }
    }
    return false;
}

} // namespace ns3

#endif /* NB_IOT_RAI_TAG_H */
