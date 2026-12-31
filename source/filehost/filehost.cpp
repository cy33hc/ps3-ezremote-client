#include <string>
#include <vector>
#include <map>

#include "filehost.h"
#include "1fichier.h"
#include "filehost/alldebrid.h"
#include "filehost/realdebrid.h"
#include "filehost/directhost.h"
#include "filehost/gdrive.h"
#include "filehost/hshop.h"
#include "filehost/mediafire.h"
#include "filehost/pixeldrain.h"
#include "filehost/vimm.h"
#include "config.h"
#include "util.h"

static std::map<std::string, std::string> cache_downloal_urls;

std::string FileHost::GetUrl()
{
    return url;
}

FileHost *FileHost::getFileHost(const std::string &url, bool use_alldebrid, bool use_realdebrid)
{
    if (use_alldebrid)
        return new AllDebridHost(url);
    if (use_realdebrid)
        return new RealDebridHost(url);
    if (GDriveHost::MatchesUrl(url))
        return new GDriveHost(url);
    if (HShopHost::MatchesUrl(url))
        return new HShopHost(url);
    if (MediaFireHost::MatchesUrl(url))
        return new MediaFireHost(url);
    if (PixelDrainHost::MatchesUrl(url))
        return new PixelDrainHost(url);
    if (VimmHost::MatchesUrl(url))
        return new VimmHost(url);
    return new DirectHost(url);
}

std::string FileHost::GetCachedDownloadUrl(std::string &hash)
{
    return cache_downloal_urls[hash];
}

void FileHost::AddCacheDownloadUrl(std::string &hash, std::string &url)
{
    std::pair<std::string, std::string> pair = std::make_pair(hash, url);
    cache_downloal_urls.erase(hash);
    cache_downloal_urls.insert(pair);
}