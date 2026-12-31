#include "common.h"
#include "directhost.h"


DirectHost::DirectHost(const std::string &url) : FileHost(url)
{
    SetReferer(UrlOrigin(url));
}

bool DirectHost::MatchesUrl(const std::string &url)
{
    static const std::string http = "http://";
    static const std::string https = "https://";

    if (url.compare(0, http.size(), http) != 0 && url.compare(0, https.size(), https) != 0)
        return false;

    const size_t scheme_pos = url.find("://");
    const size_t root_pos = url.find('/', scheme_pos + 3);
    if (root_pos == std::string::npos || root_pos == scheme_pos + 3)
        return false;

    for (size_t i = scheme_pos + 3; i < root_pos; i++)
    {
        const char c = url[i];
        if (c == '/' || c == '?' || c == '#' || c == ' ' || c == '\t' || c == '\n' ||
            c == '\v' || c == '\f' || c == '\r')
            return false;
    }
    return url.find_first_of(" \t\n\v\f\r", root_pos) == std::string::npos;
}

bool DirectHost::IsValidUrl()
{
    return MatchesUrl(url);
}

std::string DirectHost::GetDownloadUrl()
{
    return url;
}