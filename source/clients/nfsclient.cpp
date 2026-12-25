#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <cstring>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <inttypes.h>
#include <errno.h>
#include <net/net.h>
#include <nfsc/libnfs-raw-nfs.h>
#include "clients/nfsclient.h"
#include "config.h"
#include "fs.h"
#include "lang.h"
#include "windows.h"
#include "util.h"
#include "activity.h"

#define BUF_SIZE (512 * 1024)

NfsClient::NfsClient()
{
}

NfsClient::~NfsClient()
{
}

int NfsClient::NfsConnectAttempt(const std::string &url, int version, int *used_version)
{
	if (used_version != nullptr)
		*used_version = -1;

	nfs = nfs_init_context();
	if (nfs == nullptr)
	{
		sprintf(response, "%s", lang_strings[STR_FAIL_INIT_NFS_CONTEXT]);
		return 0;
	}

	struct nfs_url *nfsurl = nfs_parse_url_full(nfs, url.c_str());
	if (nfsurl == nullptr) {
		sprintf(response, "%s", nfs_get_error(nfs));
		nfs_destroy_context(nfs);
		nfs = nullptr;
		return 0;
	}

	// version >= 0: force that NFS version, overriding any version= in the URL.
	if (version >= 0 && nfs_set_version(nfs, version) != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		nfs_destroy_url(nfsurl);
		nfs_destroy_context(nfs);
		nfs = nullptr;
		return 0;
	}

	if (used_version != nullptr)
		*used_version = nfs_get_version(nfs);

	std::string export_path = std::string(nfsurl->path) + nfsurl->file;
	int ret = nfs_mount(nfs, nfsurl->server, export_path.c_str());
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		nfs_destroy_url(nfsurl);
		nfs_destroy_context(nfs);
		nfs = nullptr;
		return 0;
	}
	nfs_destroy_url(nfsurl);

	connected = true;
	return 1;
}

int NfsClient::Connect(const std::string &url, const std::string &user, const std::string &pass)
{
	int used_version = -1;

	// First try the default / URL-specified NFS version.
	if (NfsConnectAttempt(url, -1, &used_version))
		return 1;

	// Some servers (WinNFSd and some older NAS) only speak NFSv3.
	// Retry explicitly with NFSv3 unless that is what just failed.
	if (used_version != NFS_V3 && NfsConnectAttempt(url, NFS_V3, nullptr))
		return 1;

	return 0;
}

/*
 * LastResponse - return a pointer to the last response received
 */
const char *NfsClient::LastResponse()
{
	return (const char *)response;
}

/*
 * IsConnected - return true if connected to remote
 */
bool NfsClient::IsConnected()
{
	return connected;
}

/*
 * Ping - return true if connected to remote
 */
bool NfsClient::Ping()
{
	return connected;
}

/*
 * Quit - disconnect from remote
 *
 * return 1 if successful, 0 otherwise
 */
int NfsClient::Quit()
{
	if (nfs != nullptr)
	{
		nfs_umount(nfs);
		nfs_destroy_context(nfs);
		nfs = nullptr;
	}
	connected = false;
	return 1;
}

/*
 * Mkdir - create a directory at server
 *
 * return 1 if successful, 0 otherwise
 */
int NfsClient::Mkdir(const std::string &ppath)
{
	int ret = nfs_mkdir(nfs, ppath.c_str());
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}
	return 1;
}

/*
 * Rmdir - remove directory and all files under directory at remote
 *
 * return 1 if successful, 0 otherwise
 */
int NfsClient::_Rmdir(const std::string &ppath)
{
	int ret = nfs_rmdir(nfs, ppath.c_str());
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}
	return 1;
}

/*
 * Rmdir - remove directory and all files under directory at remote
 *
 * return 1 if successful, 0 otherwise
 */
int NfsClient::Rmdir(const std::string &path, bool recursive)
{
	if (Activities::Stopped())
		return 1;

	std::vector<DirEntry> list = ListDir(path);
	int ret;
	for (int i = 0; i < list.size(); i++)
	{
		if (Activities::Stopped())
			return 1;

		if (list[i].isDir && recursive)
		{
			if (list[i].name == "..")
				continue;
			ret = Rmdir(list[i].path, recursive);
			if (ret == 0)
			{
				sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_DIR_MSG], list[i].path.c_str());
				return 0;
			}
		}
		else
		{
			Activities::ItemCurrent(list[i].path);
			ret = Delete(list[i].path);
			if (ret == 0)
			{
				sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_FILE_MSG], list[i].path.c_str());
				return 0;
			}
		}
	}
	ret = _Rmdir(path);
	if (ret == 0)
	{
		sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_DIR_MSG], path.c_str());
		return 0;
	}

	return 1;
}

/*
 * Get - issue a GET command and write received data to output
 *
 * return 1 if successful, 0 otherwise
 */

int NfsClient::Get(const std::string &outputfile, const std::string &ppath, uint64_t offset)
{
	int64_t transfer_total = 0;
	if (!Size(ppath.c_str(), &transfer_total))
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}
	SetTotalBytes((uint64_t)transfer_total);
	ResetTransferredBytes();

	struct nfsfh *nfsfh = nullptr;
	int ret = nfs_open(nfs, ppath.c_str(), 0400, &nfsfh);
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}

	if (offset > 0)
	{
		ret = nfs_lseek(nfs, nfsfh, offset, SEEK_SET, NULL);
		if (ret != 0)
		{
			sprintf(response, "%s", nfs_get_error(nfs));
			nfs_close(nfs, nfsfh);
			return 0;
		}
	}

	int out;
	if (offset > 0)
	{
		// Resume: keep the partial file and append at the requested offset.
		out = FS::OpenUpdate(outputfile);
		if (out >= 0)
			FS::Seek(out, offset);
	}
	else
	{
		out = FS::Create(outputfile);
	}
	if (out < 0)
	{
		sprintf(response, "%s", lang_strings[STR_FAILED]);
		nfs_close(nfs, nfsfh);
		return 0;
	}

	void *buff = malloc(BUF_SIZE);
	int count = 0;
	while (!Activities::Stopped() && (count = nfs_read(nfs, nfsfh, BUF_SIZE, buff)) > 0)
	{
		if (count < 0)
		{
			sprintf(response, "%s", nfs_get_error(nfs));
			FS::Close(out);
			nfs_close(nfs, nfsfh);
			free((void*)buff);
			return 0;
		}
		FS::Write(out, buff, count);
		AddTransferredBytes((uint64_t)count);
		Activities::ProgressCurrent(TransferredBytes(), TotalBytes());
	}
	FS::Close(out);
	nfs_close(nfs, nfsfh);
	free((void*)buff);

	return 1;
}

int NfsClient::GetRange(const std::string &ppath, void *buffer, uint64_t size, uint64_t offset)
{
	struct nfsfh *nfsfh = nullptr;
	int ret = nfs_open(nfs, ppath.c_str(), 0400, &nfsfh);
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}

	ret = this->GetRange(nfsfh, buffer, size, offset);
	nfs_close(nfs, nfsfh);

	return ret;
}

int NfsClient::GetRange(void *fp, void *buffer, uint64_t size, uint64_t offset)
{
	struct nfsfh *nfsfh = (struct nfsfh *)fp;

	int ret = nfs_lseek(nfs, nfsfh, offset, SEEK_SET, NULL);
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}

	int count = nfs_read(nfs, nfsfh, size, buffer);
	if (count != size)
		return 0;

	return 1;
}

int NfsClient::GetRangeStream(const std::string &ppath, void *ctx, uint64_t offset, uint64_t size, RangeStreamCallback cb)
{
	if (size == 0)
		return 1;

	// One open handle for the whole range: seek to the offset and stream
	// sequentially through the callback, instead of reopening the file for
	// every block like the default GetRangeStream fallback would.
	struct nfsfh *nfsfh = nullptr;
	int ret = nfs_open(nfs, ppath.c_str(), 0400, &nfsfh);
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}

	ret = nfs_lseek(nfs, nfsfh, offset, SEEK_SET, NULL);
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		nfs_close(nfs, nfsfh);
		return 0;
	}

	char *buff = (char *)malloc(BUF_SIZE);
	if (buff == nullptr)
	{
		nfs_close(nfs, nfsfh);
		return 0;
	}

	uint64_t remaining = size;
	int ok = 1;
	while (remaining > 0)
	{
		uint32_t to_read = (uint32_t)MIN(remaining, (uint64_t)BUF_SIZE);
		int count = nfs_read(nfs, nfsfh, to_read, buff);
		if (count <= 0)
		{
			sprintf(response, "%s", nfs_get_error(nfs));
			ok = 0; // short read: the range was not fully delivered
			break;
		}
		if (cb(ctx, buff, (uint64_t)count) != (int)count)
		{
			ok = 0; // the consumer aborted the transfer
			break;
		}
		remaining -= (uint64_t)count;
	}

	free(buff);
	nfs_close(nfs, nfsfh);
	return ok;
}

bool NfsClient::SupportsRange(const std::string &path)
{
	// NFS reads take an explicit offset (see GetRange), so range requests,
	// resume and parallel downloads are all supported.
	return true;
}

int NfsClient::Copy(const std::string &ffrom, const std::string &tto)
{
	sprintf(response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
	return 0;
}

int NfsClient::Move(const std::string &ffrom, const std::string &tto)
{
	sprintf(response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
	return 0;
}

bool NfsClient::FileExists(const std::string &ppath)
{
	nfs_stat_64 st;
	int ret = nfs_stat64(nfs, ppath.c_str(), &st);
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}
	return true;
}

/*
 * Put - issue a PUT command and send data from input
 *
 * return 1 if successful, 0 otherwise
 */
int NfsClient::Put(const std::string &inputfile, const std::string &ppath, uint64_t offset)
{
	int64_t transfer_total = FS::GetSize(inputfile);
	if (transfer_total < 0)
	{
		sprintf(response, "%s", lang_strings[STR_FAILED]);
		return 0;
	}
	SetTotalBytes((uint64_t)transfer_total);
	// A resumed Put continues the byte counter at the resume offset, so the
	// progress bar reflects the whole file, not just this attempt.
	SetTransferredBytes(offset);

	int in = FS::OpenRead(inputfile);
	if (in < 0)
	{
		sprintf(response, "%s", lang_strings[STR_FAILED]);
		return 0;
	}

	if (offset > 0 && FS::Seek(in, offset) < 0)
	{
		FS::Close(in);
		sprintf(response, "%s", lang_strings[STR_FAILED]);
		return 0;
	}

	struct nfsfh *nfsfh = nullptr;
	int ret;
	if (!FileExists(ppath))
		ret = nfs_creat(nfs, ppath.c_str(), 0660, &nfsfh);
	else
	{
		ret = nfs_open(nfs, ppath.c_str(), 0660, &nfsfh);
	}

	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		FS::Close(in);
		return 0;
	}

	if (offset > 0)
	{
		// Resume: write at the offset on the remote side, after seeking the
		// local file to the same offset (same pattern as NfsClient::Get).
		ret = nfs_lseek(nfs, nfsfh, (int64_t)offset, SEEK_SET, NULL);
		if (ret != 0)
		{
			sprintf(response, "%s", nfs_get_error(nfs));
			nfs_close(nfs, nfsfh);
			FS::Close(in);
			return 0;
		}
	}

	void* buff = malloc(BUF_SIZE);
	uint64_t count = 0;
	while (!Activities::Stopped() && (count = FS::Read(in, buff, BUF_SIZE)) > 0)
	{
		if (count < 0)
		{
			sprintf(response, "%s", lang_strings[STR_FAILED]);
			FS::Close(in);
			nfs_close(nfs, nfsfh);
			free(buff);
			return 0;
		}

		ret = nfs_write(nfs, nfsfh, count, buff);
		if (ret < 0)
		{
			sprintf(response, "%s", nfs_get_error(nfs));
			FS::Close(in);
			nfs_close(nfs, nfsfh);
			free(buff);
			return 0;
		}
		AddTransferredBytes(count);
		Activities::ProgressCurrent(TransferredBytes(), TotalBytes());
	}
	FS::Close(in);
	nfs_close(nfs, nfsfh);
	free(buff);

	return 1;
}

int NfsClient::Rename(const std::string &src, const std::string &dst)
{
	int ret = nfs_rename(nfs, src.c_str(), dst.c_str());
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}
	return 1;
}

int NfsClient::Delete(const std::string &ppath)
{
	int ret = nfs_unlink(nfs, ppath.c_str());
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}
	return 1;
}

int NfsClient::Size(const std::string &ppath, int64_t *size)
{
	nfs_stat_64 st;
	int ret = nfs_stat64(nfs, ppath.c_str(), &st);
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}
	*size = st.nfs_size;
	return 1;
}

std::vector<DirEntry> NfsClient::ListDir(const std::string &path)
{
	std::vector<DirEntry> out;
	DirEntry entry;
	Util::SetupPreviousFolder(path, &entry);
	out.push_back(entry);

	struct nfsdir *nfsdir;
	struct nfsdirent *nfsdirent;

	int ret = nfs_opendir(nfs, path.c_str(), &nfsdir);
	if (ret != 0) {
		sprintf(response, "%s", nfs_get_error(nfs));
		return out;
	}

	while ((nfsdirent = nfs_readdir(nfs, nfsdir)))
	{
		DirEntry entry;

		if (!show_hidden_files && nfsdirent->name[0] == '.')
			continue;

		entry.selectable = true;
		entry.directory = path;
		entry.name = nfsdirent->name;
		if (path.length() > 0 && path[path.length() - 1] == '/')
		{
			entry.path = path + nfsdirent->name;
		}
		else
		{
			entry.path = path + "/" + nfsdirent->name;
		}

		entry.file_size = nfsdirent->size;
		struct tm tm = *localtime(&nfsdirent->mtime.tv_sec);

		entry.modified.day = tm.tm_mday;
		entry.modified.month = tm.tm_mon + 1;
		entry.modified.year = tm.tm_year + 1900;
		entry.modified.hours = tm.tm_hour;
		entry.modified.minutes = tm.tm_min;
		entry.modified.seconds = tm.tm_sec;

		switch (nfsdirent->mode & S_IFMT)
		{
		case S_IFLNK:
			entry.isLink = true;
			entry.file_size = 0;
			sprintf(entry.display_size, "%s", lang_strings[STR_LINK]);
			break;
		case S_IFREG:
			DirEntry::SetDisplaySize(&entry);
			break;
		case S_IFDIR:
			entry.isDir = true;
			entry.file_size = 0;
			sprintf(entry.display_size, "%s", lang_strings[STR_FOLDER]);
			break;
		default:
			continue;
			break;
		}
		if (entry.name != ".." && entry.name != ".")
			out.push_back(entry);

	}
	nfs_closedir(nfs, nfsdir);

	return out;
}

std::string NfsClient::GetPath(std::string ppath1, std::string ppath2)
{
	std::string path1 = ppath1;
	std::string path2 = ppath2;
	path1 = Util::Trim(Util::Trim(path1, " "), "/");
	path2 = Util::Trim(Util::Trim(path2, " "), "/");
	path1 = "/" + path1 + "/" + path2;
	return path1;
}

int NfsClient::Head(const std::string &ppath, void *buffer, uint64_t len)
{
	if (!FileExists(ppath))
	{
		return 0;
	}

	struct nfsfh *nfsfh = nullptr;
	int ret = nfs_open(nfs, ppath.c_str(), 0400, &nfsfh);
	if (ret != 0)
	{
		sprintf(response, "%s", nfs_get_error(nfs));
		return 0;
	}

	int count = nfs_read(nfs, nfsfh, len, buffer);
	nfs_close(nfs, nfsfh);
	if (count != len)
		return 0;

	return 1;
}

ClientType NfsClient::clientType()
{
	return CLIENT_TYPE_NFS;
}

uint32_t NfsClient::SupportedActions()
{
	return REMOTE_ACTION_ALL ^ REMOTE_ACTION_CUT ^ REMOTE_ACTION_COPY ^ REMOTE_ACTION_PASTE;
}

void *NfsClient::Open(const std::string &path, int flags)
{
	sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
	return nullptr;
}

void NfsClient::Close(void *fp)
{
	sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
}
