#include <lexbor/html/parser.h>
#include <lexbor/dom/interfaces/element.h>

#include "common.h"
#include "pixeldrain.h"


PixelDrainHost::PixelDrainHost(const std::string &url) : FileHost(url)
{
    SetReferer(UrlOrigin(url));
}

bool PixelDrainHost::MatchesUrl(const std::string &url)
{
    static const std::string prefix = "https://pixeldrain.com/u/";
    return url.size() > prefix.size() && url.compare(0, prefix.size(), prefix) == 0;
}

bool PixelDrainHost::IsValidUrl()
{
    return MatchesUrl(url);
}

std::string PixelDrainHost::GetDownloadUrl()
{
    static const std::string prefix = "https://pixeldrain.com/u/";
    if (!MatchesUrl(url))
        return "";
    return "https://pixeldrain.com/api/file/" + url.substr(prefix.size()) + "?download=";
}