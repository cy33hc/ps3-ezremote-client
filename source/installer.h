#ifndef __PKG_INSTALLER_H__
#define __PKG_INSTALLER_H__

#include "pkg_header.h"

class RemoteClient;
struct RemoteSettings;

namespace INSTALLER
{
    bool canInstallRemotePkg(const std::string &url);
    std::string getRemoteUrl(const std::string path, bool encodeUrl = false);
    // Client/settings-parameterized variants for the web server; getRemoteUrl returns "" for non-anonymous sites.
    std::string getRemoteUrl(RemoteClient *client, const RemoteSettings &settings,
                             const std::string &path, bool encodeUrl = false);
    int InstallRemotePkg(const std::string &path, PKGHeader *header);
    int InstallLocalPkg(const std::string &path, PKGHeader *header);
    int DownloadRapOrRif(const std::string &pkg_dir, PKGHeader *header);
    int DownloadRapOrRif(RemoteClient *client, const std::string &pkg_dir, PKGHeader *header);
    // Writes PARAM.SFO / ICON0.PNG out of a local package (decrypting when needed) for the web UI.
    // Returns false when the file is not a readable PS3 PKG; a missing SFO/icon is not an error.
    bool ExtractLocalPkg(const std::string &path, const std::string &sfo_path, const std::string &icon_path);
    // Same as ExtractLocalPkg for a package on a remote site (Head header, GetRange table/SFO/icon).
    // Returns false when the file is not a readable PS3 PKG or a range read fails.
    bool ExtractRemotePkg(RemoteClient *client, const std::string &path, const std::string &sfo_path, const std::string &icon_path);
}

#endif
