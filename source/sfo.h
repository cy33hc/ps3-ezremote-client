#ifndef EZ_SFO_H
#define EZ_SFO_H

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

// PARAM.SFO layout (all multi-byte fields little-endian; loaded byte-wise, these structs document only).
// header: magic, version, keyofs, valofs, count; entries: nameofs, alignment, type, valsize, totalsize, dataofs.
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
