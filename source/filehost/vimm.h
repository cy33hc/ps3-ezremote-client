#ifndef EZ_VIMM_HOST_H
#define EZ_VIMM_HOST_H

#include "filehost.h"

class VimmHost : public FileHost
{
public:
    VimmHost(const std::string &url);
    bool IsValidUrl();
    std::string GetDownloadUrl();

    static bool MatchesUrl(const std::string &url);
};

#endif