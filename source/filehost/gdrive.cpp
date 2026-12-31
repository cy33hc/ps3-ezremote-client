#include "common.h"
#include "config.h"
#include "gdrive.h"

GDriveHost::GDriveHost(const std::string &url) : FileHost(url)
{
    SetReferer(UrlOrigin(url));
}

bool GDriveHost::MatchesUrl(const std::string &url)
{
    static const std::string file_prefix = "https://drive.google.com/file/d/";
    static const std::string host_prefix = "https://drive.google.com/";

    if (url.size() > file_prefix.size() && url.compare(0, file_prefix.size(), file_prefix) == 0)
        return true;

    if (url.size() <= host_prefix.size() || url.compare(0, host_prefix.size(), host_prefix) != 0)
        return false;

    const size_t uc = url.find("uc?", host_prefix.size());
    if (uc == std::string::npos || uc + 3 > url.size())
        return false;
    const size_t key = uc + 3;
    if (url.compare(key, 3, "id=") != 0 && url.compare(key, 7, "export=") != 0)
        return false;
    const size_t amp = url.find('&', key);
    if (amp == std::string::npos || amp + 1 > url.size())
        return false;
    return url.compare(amp + 1, 3, "id=") == 0 || url.compare(amp + 1, 7, "export=") == 0;
}

bool GDriveHost::IsValidUrl()
{
    return MatchesUrl(url);
}

std::string GDriveHost::GetDownloadUrl()
{
    // The share page no longer carries a download-form (Google moved to a
    // JS-driven viewer), and large files sit behind a "Download warning"
    // confirmation page. Pull the file id out of the URL and build the direct
    // usercontent URL instead: confirm=t skips the warning page and serves the
    // file as application/octet-stream, Range included, so the size probe and
    // the parallel/resumable downloads all work against it.
    static const std::string file_prefix = "https://drive.google.com/file/d/";
    std::string file_id;

    if (url.size() > file_prefix.size() && url.compare(0, file_prefix.size(), file_prefix) == 0)
    {
        size_t end = url.find_first_of("/?#", file_prefix.size());
        if (end == std::string::npos)
            end = url.size();
        file_id = url.substr(file_prefix.size(), end - file_prefix.size());
    }
    else
    {
        size_t pos = url.rfind("?id=");
        const size_t pos2 = url.rfind("&id=");
        if (pos2 != std::string::npos && (pos == std::string::npos || pos2 > pos))
            pos = pos2;
        if (pos != std::string::npos)
        {
            size_t end = url.find('&', pos + 4);
            if (end == std::string::npos)
                end = url.size();
            file_id = url.substr(pos + 4, end - (pos + 4));
        }
    }

    if (file_id.empty())
        return "";

    return "https://drive.usercontent.google.com/download?id=" + file_id + "&export=download&confirm=t";
}