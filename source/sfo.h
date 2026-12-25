#ifndef EZ_SFO_H
#define EZ_SFO_H

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

// PARAM.SFO layout (ported from the PS4 client; all multi-byte fields are
// little-endian on disk, so the PS3 code loads them byte-wise instead of
// casting through these structs — they document the layout only):
//
//   header:          magic(4) version(4) keyofs(4) valofs(4) count(4)
//   entries[count]:  nameofs(2) alignment(1) type(1) valsize(4) totalsize(4) dataofs(4)
//   key table at keyofs, value table at valofs.
//
// type 0x02 = UTF-8 string, 0x04 = uint32.
struct SfoHeader
{
    uint32_t magic;
    uint32_t version;
    uint32_t keyofs;
    uint32_t valofs;
    uint32_t count;
} __attribute__((packed));

struct SfoEntry
{
    uint16_t nameofs;
    uint8_t alignment;
    uint8_t type;
    uint32_t valsize;
    uint32_t totalsize;
    uint32_t dataofs;
} __attribute__((packed));

namespace SFO
{
    // Value of `name`, or nullptr when absent. The pointer refers into
    // `buffer`, which must outlive the result.
    const char *GetString(const char *buffer, size_t size, const char *name);

    // Parses every entry into a key/value map; integer values become decimal
    // strings. Returns an empty map for a malformed or truncated SFO.
    std::map<std::string, std::string> GetParams(const char *buffer, size_t size);
}

#endif
