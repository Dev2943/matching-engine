// protocol.hpp — an ITCH-flavoured binary market data protocol.
//
// Real exchange feeds (NASDAQ ITCH, CME MDP3) are packed, big-endian, and
// length-prefixed. We reproduce that shape so the decoder faces the same
// problems: unaligned loads, byte swapping, and variable-length framing.
#pragma once

#include <cstdint>
#include <cstring>

namespace md {

constexpr uint16_t kMaxSymbols = 8;

enum class MsgType : uint8_t {
    Add     = 'A',  // new resting order
    Cancel  = 'X',  // partial cancel — reduce displayed qty
    Delete  = 'D',  // full removal
    Execute = 'E',  // execution against a resting order
    Replace = 'U',  // cancel/replace: old id dies, new id takes new priority
};

#pragma pack(push, 1)

struct Header {
    uint16_t len;     // BE, total bytes including this header
    uint8_t  type;    // MsgType
    uint16_t symbol;  // BE, symbol locate id
    uint64_t ts;      // BE, exchange send timestamp (ns since midnight)
};
static_assert(sizeof(Header) == 13, "header must be packed to 13 bytes");

struct AddOrderMsg {
    Header   h;
    uint64_t order_id;  // BE
    uint32_t price;     // BE, in ticks
    uint32_t qty;       // BE
    uint8_t  side;      // 'B' | 'S'
};

struct ReduceMsg {  // Cancel and Execute share a layout
    Header   h;
    uint64_t order_id;
    uint32_t qty;
};

struct DeleteMsg {
    Header   h;
    uint64_t order_id;
};

struct ReplaceMsg {
    Header   h;
    uint64_t old_order_id;
    uint64_t new_order_id;
    uint32_t price;
    uint32_t qty;
};

#pragma pack(pop)

// ---- unaligned big-endian loads --------------------------------------------
// memcpy is the only strictly-legal way to do an unaligned load in C++, and
// every compiler folds it into a single mov. __builtin_bswap becomes one BSWAP.

inline uint16_t load_be16(const void* p) {
    uint16_t v;
    std::memcpy(&v, p, sizeof v);
    return __builtin_bswap16(v);
}
inline uint32_t load_be32(const void* p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof v);
    return __builtin_bswap32(v);
}
inline uint64_t load_be64(const void* p) {
    uint64_t v;
    std::memcpy(&v, p, sizeof v);
    return __builtin_bswap64(v);
}

inline void store_be16(void* p, uint16_t v) {
    v = __builtin_bswap16(v);
    std::memcpy(p, &v, sizeof v);
}
inline void store_be32(void* p, uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(p, &v, sizeof v);
}
inline void store_be64(void* p, uint64_t v) {
    v = __builtin_bswap64(v);
    std::memcpy(p, &v, sizeof v);
}

// ---- decoded, host-order event ---------------------------------------------
// Sized to exactly one cache line so a ring slot never straddles two lines.

struct alignas(64) Event {
    uint64_t exch_ts;    // exchange timestamp from the wire
    uint64_t ingress;    // TSC stamped the instant we saw the bytes
    uint64_t id_a;       // order id (or old id for Replace)
    uint64_t id_b;       // new id for Replace
    uint32_t price;
    uint32_t qty;
    uint16_t symbol;
    uint8_t  type;
    uint8_t  side;
    uint8_t  _pad[20];
};
static_assert(sizeof(Event) == 64, "Event must be exactly one cache line");

// Decode one framed message. Returns bytes consumed, or 0 if the buffer holds
// an incomplete frame (the caller should wait for more bytes).
inline size_t decode(const uint8_t* buf, size_t avail, Event& out) {
    if (avail < sizeof(Header)) return 0;
    const uint16_t len = load_be16(buf);
    if (len < sizeof(Header) || avail < len) return 0;

    out.ingress = 0;
    out.type    = buf[2];
    out.symbol  = load_be16(buf + 3);
    out.exch_ts = load_be64(buf + 5);
    out.id_b    = 0;
    out.price   = 0;
    out.qty     = 0;
    out.side    = 0;

    const uint8_t* body = buf + sizeof(Header);
    switch (static_cast<MsgType>(out.type)) {
        case MsgType::Add:
            out.id_a  = load_be64(body);
            out.price = load_be32(body + 8);
            out.qty   = load_be32(body + 12);
            out.side  = body[16];
            break;
        case MsgType::Cancel:
        case MsgType::Execute:
            out.id_a = load_be64(body);
            out.qty  = load_be32(body + 8);
            break;
        case MsgType::Delete:
            out.id_a = load_be64(body);
            break;
        case MsgType::Replace:
            out.id_a  = load_be64(body);
            out.id_b  = load_be64(body + 8);
            out.price = load_be32(body + 16);
            out.qty   = load_be32(body + 20);
            break;
        default:
            break;  // unknown type: framed correctly, skipped by length
    }
    return len;
}

}  // namespace md
