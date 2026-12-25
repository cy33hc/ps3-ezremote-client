#ifndef __PKG_INSTALLER_H__
#define __PKG_INSTALLER_H__

#include "pkg_header.h"

class RemoteClient;
struct RemoteSettings;

namespace INSTALLER
{
    bool canInstallRemotePkg(const std::string &url);
    std::string getRemoteUrl(const std::string path, bool encodeUrl = false);
    // Client/settings-parameterized variants for the web server: the native
    // versions above read the remote_settings global and the browsing client.
    // getRemoteUrl returns "" when the site is not an anonymous
    // WebDAV/HTTP source (the package queue cannot fetch it).
    std::string getRemoteUrl(RemoteClient *client, const RemoteSettings &settings,
                             const std::string &path, bool encodeUrl = false);
    int InstallRemotePkg(const std::string &path, PKGHeader *header);
    int InstallLocalPkg(const std::string &path, PKGHeader *header);
    int DownloadRapOrRif(const std::string &pkg_dir, PKGHeader *header);
    int DownloadRapOrRif(RemoteClient *client, const std::string &pkg_dir, PKGHeader *header);
    // Writes PARAM.SFO / ICON0.PNG out of a local package (decrypting it when
    // needed) so the web UI can show package info. Returns false when the
    // file is not a readable PS3 PKG; a missing SFO/icon inside a valid PKG
    // is not an error (the caller checks which files appeared).
    bool ExtractLocalPkg(const std::string &path, const std::string &sfo_path, const std::string &icon_path);
    // Same as ExtractLocalPkg for a package that lives on a remote site: the
    // header is read with client->Head and the entry table / SFO / icon with
    // client->GetRange. Returns false when the file is not a readable PS3
    // PKG or a range read fails; a missing SFO/icon is not an error.
    bool ExtractRemotePkg(RemoteClient *client, const std::string &path, const std::string &sfo_path, const std::string &icon_path);
}

#endif
