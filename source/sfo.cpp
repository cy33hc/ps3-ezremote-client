#include <stdio.h>
#include <string.h>

#include "sfo.h"

// The SFO format is little-endian on disk while the PS3 host is big-endian,
// so every multi-byte field is loaded byte-wise (see sfo.h).
static uint16_t LoadLe16(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

static uint32_t LoadLe32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

namespace SFO
{
    // "\0PSF" — the SFO magic as it appears on disk.
    static const uint8_t kSfoMagic[4] = {0x00, 0x50, 0x53, 0x46};

    // NUL-terminated string at `offset`, or nullptr when the buffer ends
    // before a terminator.
    static const char *FindString(const uint8_t *buffer, size_t size, size_t offset)
    {
        if (offset >= size)
            return nullptr;

        const char *text = (const char *)buffer + offset;
        const char *end = (const char *)memchr(text, '\0', size - offset);
        return end != nullptr ? text : nullptr;
    }

    const char *GetString(const char *buffer, size_t size, const char *name)
    {
        if (buffer == nullptr || name == nullptr || size < 20)
            return nullptr;

        const uint8_t *data = (const uint8_t *)buffer;
        if (memcmp(data, kSfoMagic, 4) != 0)
            return nullptr;

        const uint32_t keyofs = LoadLe32(data + 8);
        const uint32_t valofs = LoadLe32(data + 12);
        const uint32_t count = LoadLe32(data + 16);
        if (count > (size - 20) / 16)
            return nullptr;

        for (uint32_t i = 0; i < count; i++)
        {
            const uint8_t *entry = data + 20 + (size_t)i * 16;
            const char *key = FindString(data, size, (size_t)keyofs + LoadLe16(entry));
            if (key != nullptr && strcmp(key, name) == 0)
                return FindString(data, size, (size_t)valofs + LoadLe32(entry + 12));
        }

        return nullptr;
    }

    std::map<std::string, std::string> GetParams(const char *buffer, size_t size)
    {
        std::map<std::string, std::string> out;

        if (buffer == nullptr || size < 20)
            return out;

        const uint8_t *data = (const uint8_t *)buffer;
        if (memcmp(data, kSfoMagic, 4) != 0)
            return out;

        const uint32_t keyofs = LoadLe32(data + 8);
        const uint32_t valofs = LoadLe32(data + 12);
        const uint32_t count = LoadLe32(data + 16);
        if (count > (size - 20) / 16)
            return out;

        for (uint32_t i = 0; i < count; i++)
        {
            const uint8_t *entry = data + 20 + (size_t)i * 16;
            const uint8_t type = entry[3];
            const char *key = FindString(data, size, (size_t)keyofs + LoadLe16(entry));
            if (key == nullptr)
                continue;

            const size_t value_at = (size_t)valofs + LoadLe32(entry + 12);

            if (type == 0x02)
            {
                const char *value = FindString(data, size, value_at);
                if (value != nullptr)
                    out.insert(std::make_pair(key, value));
            }
            else if (value_at + 4 <= size)
            {
                char value[16];
                snprintf(value, sizeof(value), "%u", LoadLe32(data + value_at));
                out.insert(std::make_pair(key, value));
            }
        }

        return out;
    }
}
