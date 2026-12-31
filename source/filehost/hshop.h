#ifndef EZ_HSHOP_HOST_H
#define EZ_HSHOP_HOST_H

#include "filehost.h"

class HShopHost : public FileHost
{
public:
    HShopHost(const std::string &url);
    bool IsValidUrl();
    std::string GetDownloadUrl();

    static bool MatchesUrl(const std::string &url);
};

#endif