#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <polarssl/sha1.h>
#include <polarssl/sha256.h>
#include <polarssl/aes.h>
#include "clients/webdav.h"
#include "clients/remote_client.h"
#include "clients/baseclient.h"
#include "crypt.h"
#include "pdb_data.h"
#include "pdb.h"
#include "installer.h"
#include "util.h"
#include "config.h"
#include "windows.h"
#include "lang.h"
#include "fs.h"
#include "pkg_header.h"
#include "remote_pool.h"

static BaseClient *playstation_client;

namespace INSTALLER
{
	// PS3 NPDRM PKG data is encrypted. Retail packages (pkg_type 0x8000) use
	// AES-128-CTR with the fixed npdrm key and the header RIV (0x70) as the
	// initial counter block; debug/homebrew packages XOR a SHA-1 keystream
	// derived from the QA digest (0x60). The entry table sits at the start of
	// the data section and is encrypted the same way. Key and constructions
	// are public (psdevwiki "Keys": npdrm_pkg_ps3_aes_key) and match PyKG /
	// pkg-viewer, verified against retail and debug samples.
	static const uint8_t kPs3NpdrmKey[16] = {
		0x2e, 0x7b, 0x71, 0xd7, 0xc9, 0xc9, 0xa1, 0x4e,
		0xa3, 0x22, 0x1f, 0x18, 0x88, 0x28, 0xb8, 0xf8
	};

	// Caps for one decrypted range and for the SFO/icon entries; they bound
	// the scratch buffer (tables, names, SFOs and icons are far below these).
	const uint64_t kMaxPkgDecryptSize = 8 * 1024 * 1024;
	const uint64_t kMaxPkgSfoSize = 1024 * 1024;
	const uint64_t kMaxPkgIconSize = 4 * 1024 * 1024;

	int DownloadIcon(PKGHeader *header, const std::string &icon_path)
	{
		char icon_url[256];
		char icon_file[256];
		uint8_t hmac[20];
		uint32_t sz;

		if (playstation_client == nullptr)
		{
			playstation_client = new BaseClient();
			if (!playstation_client->Connect("http://tmdb.np.dl.playstation.net", "", ""))
			{
				return 0;
			}
		}

		char download_path[256];

		snprintf(download_path, sizeof(download_path) - 1, "%.9s_00", header->content_id + 7);
		sha1_hmac(tmdb_hmac_key, sizeof(tmdb_hmac_key), (uint8_t *)download_path, 12, hmac);

		snprintf(download_path, sizeof(download_path) - 1, "/tmdb/%.9s_00_%lX%lX%X/ICON0.PNG", header->content_id + 7,
				 ((uint64_t *)hmac)[0],
				 ((uint64_t *)hmac)[1],
				 ((uint32_t *)hmac)[4]);

		if (!playstation_client->FileExists(download_path))
		{
			return 0;
		}

		int ret = playstation_client->Get(icon_path, download_path);

		return ret;
	}

	int DownloadRapOrRif(const std::string &remot_pkg_dir, PKGHeader *header)
	{
		return DownloadRapOrRif(RemotePool::CurrentClient(), remot_pkg_dir, header);
	}

	int DownloadRapOrRif(RemoteClient *client, const std::string &remot_pkg_dir, PKGHeader *header)
	{
		char rap_url[512];
		char rif_url[512];
		char rap_path[512];
		char rif_path[512];
		int ret;

		snprintf(rap_url, sizeof(rap_url) - 1, "%s/%s.rap", remot_pkg_dir.c_str(), header->content_id);
		snprintf(rif_url, sizeof(rif_url) - 1, "%s/%s.rif", remot_pkg_dir.c_str(), header->content_id);
		snprintf(rap_path, sizeof(rap_path) - 1, "%s/%s.rap", temp_folder, header->content_id);
		snprintf(rif_path, sizeof(rif_path) - 1, "%s/%s.rif", temp_folder, header->content_id);

		if (client == nullptr)
			return 0;

		if (client->FileExists(rap_url))
		{
			ret = client->Get(rap_path, rap_url);
			if (ret == 0)
				return 0;
			return 1;
		}
		else
		{
			snprintf(rap_url, sizeof(rap_url) - 1, "%s/exdata/%s.rap", remot_pkg_dir.c_str(), header->content_id);
			if (client->FileExists(rap_url))
			{
				ret = client->Get(rap_path, rap_url);
				if (ret == 0)
					return 0;
				return 1;
			}
		}

		if (client->FileExists(rif_url))
		{
			ret = client->Get(rif_path, rif_url);
			if (ret == 0)
				return 0;
			return 1;
		}
		else
		{
			snprintf(rif_url, sizeof(rif_url) - 1, "%s/exdata/%s.rif", remot_pkg_dir.c_str(), header->content_id);
			if (client->FileExists(rif_url))
			{
				ret = client->Get(rif_path, rif_url);
				if (ret == 0)
					return 0;
				return 1;
			}
		}

		return 0;
	}

	std::string getRemoteUrl(const std::string path, bool encodeUrl)
	{
		if (strlen(remote_settings->username) == 0 && strlen(remote_settings->password) == 0 &&
			(RemotePool::CurrentClient()->clientType() == CLIENT_TYPE_WEBDAV || RemotePool::CurrentClient()->clientType() == CLIENT_TYPE_HTTP_SERVER))
		{
			std::string full_url = WebDAVClient::GetHttpUrl(remote_settings->server + path);
			size_t scheme_pos = full_url.find("://");
			if (scheme_pos == std::string::npos)
				return "";
			size_t root_pos = full_url.find("/", scheme_pos + 3);
			std::string host = full_url.substr(0, root_pos);
			std::string path = full_url.substr(root_pos);

			if (encodeUrl)
			{
				path = CHTTPClient::EncodeUrl(path);
			}

			return host + path;
		}

		return "";
	}

	std::string getRemoteUrl(RemoteClient *client, const RemoteSettings &settings,
							 const std::string &path, bool encodeUrl)
	{
		if (client == nullptr)
			return "";
		if (strlen(settings.username) == 0 && strlen(settings.password) == 0 &&
			(client->clientType() == CLIENT_TYPE_WEBDAV || client->clientType() == CLIENT_TYPE_HTTP_SERVER))
		{
			std::string full_url = WebDAVClient::GetHttpUrl(std::string(settings.server) + path);
			size_t scheme_pos = full_url.find("://");
			if (scheme_pos == std::string::npos)
				return "";
			size_t root_pos = full_url.find("/", scheme_pos + 3);
			std::string host = full_url.substr(0, root_pos);
			std::string url_path = full_url.substr(root_pos);

			if (encodeUrl)
			{
				url_path = CHTTPClient::EncodeUrl(url_path);
			}

			return host + url_path;
		}

		return "";
	}

	bool canInstallRemotePkg(const std::string &url)
	{
		if (strlen(remote_settings->username) == 0 && strlen(remote_settings->password) == 0 &&
			(RemotePool::CurrentClient()->clientType() == CLIENT_TYPE_WEBDAV || RemotePool::CurrentClient()->clientType() == CLIENT_TYPE_HTTP_SERVER))
		{
			return true;
		}
		return false;
	}

	int InstallRemotePkg(const std::string &url, PKGHeader *header)
	{
		if (url.empty())
			return 0;

		int ret;
		char queue_task_dir[256];
		char temp_path[256];

		uint32_t install_task_id = PDB::GetNextQueueTaskId();
		snprintf(queue_task_dir, sizeof(queue_task_dir) - 1, "%s/%d", PKG_QUEUE_FOLDER, install_task_id);

		FS::MkDirs(queue_task_dir);

		snprintf(temp_path, 255, "%s/ICON_FILE", queue_task_dir);
		if (!DownloadIcon(header, temp_path))
		{
			FS::Save(temp_path, iconfile_data, iconfile_data_size);
		}

		snprintf(temp_path, 255, "%s/%s.pkg", queue_task_dir, header->content_id);
		FS::Save(temp_path, "ezRemote-Client PS3", 19);
		truncate(temp_path, Util::BE64((uint8_t*)&header->pkg_size));

		if (!PDB::CreateQueuePDBFiles(queue_task_dir, url, header))
			return 0;

		return 1;
	}

	int CreateRif(char *rap, PKGHeader *header)
	{
		char path[256];
		char rif_path[256];
		char *lic_path = NULL;

		if (selected_ps3account != nullptr)
		{
			snprintf(path, sizeof(path) - 1, "%s%s", selected_ps3account->home_dir, "/exdata/act.dat");
			if (FS::FileExists(path))
			{
				snprintf(path, sizeof(path) - 1, "%s%s", selected_ps3account->home_dir, "/exdata/");
				lic_path = path;
			}
		}

		if (!lic_path)
		{
			return 1;
		}

		snprintf(rif_path, sizeof(rif_path)-1, "%s%s.rif", lic_path, header->content_id);
		if (!FS::FileExists(rif_path))
		{
			if (!rap2rif((uint8_t*)rap, header->content_id, lic_path))
			{
				return 0;
			}
		}

		return 1;
	}

	int InstallLocalPkg(const std::string &path, PKGHeader *header)
	{
		int ret;
		char install_task_dir[256];
		char temp_path[256];
		char icon_file[256];
		char rif_path[256];
		char home_path[256];

		if (header->pkg_magic != PKG_MAGIC)
			return 0;

		uint32_t install_task_id = PDB::GetNextInstallTaskId();
		snprintf(install_task_dir, sizeof(install_task_dir) - 1, "%s/%d", PKG_INSTALL_FOLDER, install_task_id);

		FS::MkDirs(install_task_dir);

		snprintf(temp_path, 255, "%s/%s.png", TMP_FOLDER_PATH, header->content_id);
		if (!DownloadIcon(header, temp_path))
		{
			FS::Save(temp_path, iconfile_data, iconfile_data_size);
		}

		snprintf(icon_file, sizeof(icon_file) - 1, "%s/ICON_FILE", install_task_dir);
		FS::Rename(temp_path, icon_file);

		snprintf(temp_path, 255, "%s/%s.pkg", install_task_dir, header->content_id);
		FS::Rename(path, temp_path);

		snprintf(temp_path, 255, "%s/%s.rap", temp_folder, header->content_id);
		if (FS::FileExists(temp_path) && selected_ps3account != nullptr)
		{
			std::vector<char> rap_data = FS::Load(temp_path);
			CreateRif(rap_data.data(), header);
		}
		else
		{
			snprintf(temp_path, 255, "%s/%s.rif", temp_folder, header->content_id);
			if (FS::FileExists(temp_path))
			{
				if (selected_ps3account != nullptr)
				{
					snprintf(rif_path, sizeof(rif_path) - 1, "%s%s", selected_ps3account->home_dir, "/exdata/act.dat");
					if (FS::FileExists(rif_path))
					{
						snprintf(rif_path, sizeof(rif_path) - 1, "%s/exdata/%s.rif", selected_ps3account->home_dir, header->content_id);
						if (!FS::FileExists(rif_path))
							FS::Rename(temp_path, rif_path);
					}
				}
			}
		}

		if (!PDB::CreateInstallPDBFiles(install_task_dir, header))
			return 0;

		return 1;
	}

	// ---------- local PKG inspection (web /pkg_info, plan §4.3) ----------
	// (kPs3NpdrmKey and the size caps live at the top of this namespace.)

	// Adds a 64-bit value to a 128-bit big-endian counter with wraparound
	// (mod 2^128), matching the CTR construction used by retail packages.
	static void Ps3CounterAddBe128(uint8_t *counter, uint64_t value)
	{
		const uint64_t low_old = Util::BE64(counter + 8);
		const uint64_t low_new = low_old + value;
		const uint32_t carry = (low_new < low_old) ? 1 : 0;

		for (int i = 0; i < 8; i++)
			counter[8 + i] = (uint8_t)(low_new >> (56 - 8 * i));

		if (carry != 0)
		{
			const uint64_t high = Util::BE64(counter) + 1;
			for (int i = 0; i < 8; i++)
				counter[i] = (uint8_t)(high >> (56 - 8 * i));
		}
	}

	static void Ps3CounterIncBe128(uint8_t *counter)
	{
		for (int i = 15; i >= 0; i--)
		{
			if (++counter[i] != 0)
				break;
		}
	}

	// ---------- PKG range reading (shared by the local and remote paths) ----------

	// Reads `size` bytes at an absolute file offset into `out`. The PKG
	// inspection code below works the same over a local fd and a remote
	// client, so every raw read goes through this hook.
	typedef bool (*PkgRangeRead)(void *ctx, uint64_t offset, uint64_t size, uint8_t *out);

	struct FdReadCtx
	{
		int fd;
	};

	static bool FdRangeRead(void *ctx, uint64_t offset, uint64_t size, uint8_t *out)
	{
		FdReadCtx *c = static_cast<FdReadCtx *>(ctx);
		FS::Seek(c->fd, offset);
		return FS::Read(c->fd, out, (uint32_t)size) == (int)size;
	}

	struct ClientReadCtx
	{
		RemoteClient *client;
		const std::string *path;
	};

	static bool ClientRangeRead(void *ctx, uint64_t offset, uint64_t size, uint8_t *out)
	{
		ClientReadCtx *c = static_cast<ClientReadCtx *>(ctx);
		return c->client->GetRange(*c->path, out, size, offset) == 1;
	}

	// XORs one decrypted 16-byte block into `out`, bounded so only the bytes
	// the caller's `size`-byte buffer holds are ever written. `out` index k
	// maps to block-stream byte (k + pre); block `block_index` covers stream
	// bytes [block_index*16, block_index*16+16). The block-aligned writes
	// this replaces spilled up to 15 bytes past the buffer (heap corruption
	// on the first entry-name read of any non-multiple-of-16 size).
	static void CopyDecryptedBlock(uint8_t *out, const uint8_t *enc_blk,
								   const uint8_t *ks, uint64_t block_index,
								   uint32_t pre, uint64_t size)
	{
		const uint64_t block_lo = block_index * 16;
		const uint64_t lo = (block_lo >= pre) ? (block_lo - pre) : 0;
		const uint64_t hi_block = block_lo + 16 - pre;
		const uint64_t hi = (hi_block < size) ? hi_block : size;
		for (uint64_t k = lo; k < hi; k++)
			out[k] = (uint8_t)(enc_blk[k + pre - block_lo] ^ ks[k + pre - block_lo]);
	}

	// Decrypts `size` bytes at `pos` (relative to the data section start)
	// into `out`. Both keystreams are per-block seekable, so only the blocks
	// overlapping the range are processed. Writes exactly `size` bytes; the
	// block-aligned intermediate never spills past the caller's buffer.
	// Returns false when the range is too large or a read/decrypt step fails.
	static bool DecryptPkgRange(PkgRangeRead read, void *ctx, uint64_t data_offset, bool retail,
								const uint8_t *keymat, uint64_t pos,
								uint64_t size, uint8_t *out)
	{
		if (size == 0)
			return true;
		if (size > kMaxPkgDecryptSize)
			return false;

		const uint64_t block_start = pos & ~0xFULL;
		const uint32_t pre = (uint32_t)(pos & 0xF);
		const uint64_t blocks = (pre + size + 15) / 16;

		std::vector<uint8_t> enc((size_t)(blocks * 16));
		if (!read(ctx, data_offset + block_start, blocks * 16, enc.data()))
			return false;

		if (retail)
		{
			// AES-128-CTR: counter block = RIV + absolute block index.
			aes_context ctx;
			aes_init(&ctx);
			if (aes_setkey_enc(&ctx, kPs3NpdrmKey, 128) != 0)
			{
				aes_free(&ctx);
				return false;
			}

			uint8_t counter[16];
			memcpy(counter, keymat, 16);
			Ps3CounterAddBe128(counter, block_start / 16);

			for (uint64_t i = 0; i < blocks; i++)
			{
				uint8_t ks[16];
				if (aes_crypt_ecb(&ctx, AES_ENCRYPT, counter, ks) != 0)
				{
					aes_free(&ctx);
					return false;
				}
				CopyDecryptedBlock(out, enc.data() + i * 16, ks, i, pre, size);
				Ps3CounterIncBe128(counter);
			}
			aes_free(&ctx);
		}
		else
		{
			// Debug keystream: SHA-1(qa0||qa0||qa1||qa1||0x00*24||be64(block
			// index)), first 16 bytes per block.
			uint8_t buf[64];
			memset(buf, 0, sizeof(buf));
			memcpy(buf, keymat, 8);
			memcpy(buf + 8, keymat, 8);
			memcpy(buf + 16, keymat + 8, 8);
			memcpy(buf + 24, keymat + 8, 8);

			for (uint64_t i = 0; i < blocks; i++)
			{
				const uint64_t index = block_start / 16 + i;
				for (int j = 0; j < 8; j++)
					buf[56 + j] = (uint8_t)(index >> (56 - 8 * j));

				uint8_t digest[20];
				sha1(buf, sizeof(buf), digest);
				CopyDecryptedBlock(out, enc.data() + i * 16, digest, i, pre, size);
			}
		}

		return true;
	}

	// Writes a decrypted range to `target` only when it starts with
	// `signature`, so a corrupt table cannot poison the temp file. A wrong
	// signature is not an I/O error: the file is simply skipped.
	static bool ExtractPkgEntry(PkgRangeRead read, void *ctx, uint64_t data_offset, bool retail,
								const uint8_t *keymat, uint64_t offset,
								uint64_t size, const uint8_t *signature,
								const std::string &target)
	{
		std::vector<uint8_t> data((size_t)size);
		if (!DecryptPkgRange(read, ctx, data_offset, retail, keymat, offset, size, data.data()))
			return false;

		if (data.size() < 4 || memcmp(data.data(), signature, 4) != 0)
			return true;

		const int out = FS::Create(target);
		if (out < 0)
			return false;
		FS::Write(out, data.data(), (uint32_t)data.size());
		FS::Close(out);
		return true;
	}

	// Validated PKG layout shared by the local and remote inspection paths.
	struct PkgLayout
	{
		bool retail;
		uint32_t file_count;
		uint64_t data_offset;
		uint64_t data_size;
		const uint8_t *keymat; // points into the header buffer
	};

	// Validates the 0x80-byte header (magic, platform, file count, data
	// section) and fills the decode parameters. keymat points into `hdr`, so
	// the caller must keep the header buffer alive.
	static bool ParsePkgHeader(const uint8_t *hdr, PkgLayout *layout)
	{
		if (Util::BE32(hdr) != PKG_MAGIC)
			return false;
		if (Util::BE16(hdr + 6) != PKG_PLATFORM_TYPE_PS3)
			return false;

		layout->retail = Util::BE16(hdr + 4) == PKG_RELEASE_TYPE_RELEASE;
		layout->file_count = Util::BE32(hdr + 0x14);
		layout->data_offset = Util::BE64(hdr + 0x20);
		layout->data_size = Util::BE64(hdr + 0x28);
		layout->keymat = layout->retail ? hdr + 0x70 : hdr + 0x60;

		if (layout->file_count == 0 || layout->file_count >= 100000)
			return false;
		if (layout->data_offset == 0 || layout->data_size == 0)
			return false;
		if ((uint64_t)layout->file_count * 32 > layout->data_size)
			return false;

		return true;
	}

	// Walks the decrypted entry table for PARAM.SFO / ICON0.PNG and writes
	// them out (signature-checked). Shared by ExtractLocalPkg and
	// ExtractRemotePkg; returns false when a table read or a found entry's
	// extraction fails.
	static bool ExtractPkgSfoIcon(PkgRangeRead read, void *ctx, const PkgLayout &layout,
								  const std::string &sfo_path, const std::string &icon_path)
	{
		// The entry table sits at the start of the (encrypted) data section.
		std::vector<uint8_t> table((size_t)layout.file_count * 32);
		bool ok = DecryptPkgRange(read, ctx, layout.data_offset, layout.retail, layout.keymat,
								  0, table.size(), table.data());

		uint64_t sfo_offset = 0;
		uint64_t sfo_size = 0;
		uint64_t icon_offset = 0;
		uint64_t icon_size = 0;

		if (ok)
		{
			for (uint32_t i = 0; i < layout.file_count && (sfo_size == 0 || icon_size == 0); i++)
			{
				const uint8_t *entry = table.data() + (size_t)i * 32;
				const uint32_t name_offset = Util::BE32(entry);
				const uint32_t name_size = Util::BE32(entry + 4);
				const uint64_t file_offset = Util::BE64(entry + 8);
				const uint64_t file_size = Util::BE64(entry + 16);

				// Offsets are relative to the data section; skip entries
				// that do not fit inside it.
				if (name_size > layout.data_size || name_offset > layout.data_size - name_size)
					continue;
				if (file_size > layout.data_size || file_offset > layout.data_size - file_size)
					continue;

				std::vector<uint8_t> name(name_size > 0 ? name_size : 1);
				if (name_size > 0 &&
					!DecryptPkgRange(read, ctx, layout.data_offset, layout.retail, layout.keymat,
									 name_offset, name_size, name.data()))
					continue;

				size_t name_len = 0;
				while (name_len < name_size && name[name_len] != 0)
					name_len++;

				const std::string entry_name((const char *)name.data(), name_len);
				if (strcasecmp(entry_name.c_str(), "PARAM.SFO") == 0)
				{
					if (sfo_size == 0 && file_size > 0 && file_size <= kMaxPkgSfoSize)
					{
						sfo_offset = file_offset;
						sfo_size = file_size;
					}
				}
				else if (strcasecmp(entry_name.c_str(), "ICON0.PNG") == 0)
				{
					if (icon_size == 0 && file_size > 0 && file_size <= kMaxPkgIconSize)
					{
						icon_offset = file_offset;
						icon_size = file_size;
					}
				}
			}

			static const uint8_t kSfoSig[4] = {0x00, 0x50, 0x53, 0x46};
			static const uint8_t kPngSig[4] = {0x89, 0x50, 0x4E, 0x47};

			if (sfo_size > 0)
				ok = ExtractPkgEntry(read, ctx, layout.data_offset, layout.retail, layout.keymat,
									 sfo_offset, sfo_size, kSfoSig, sfo_path);
			if (ok && icon_size > 0)
				ok = ExtractPkgEntry(read, ctx, layout.data_offset, layout.retail, layout.keymat,
									 icon_offset, icon_size, kPngSig, icon_path);
		}

		return ok;
	}

	bool ExtractLocalPkg(const std::string &path, const std::string &sfo_path, const std::string &icon_path)
	{
		// Header: magic, release type, platform, file count, data section,
		// QA digest (0x60) and RIV (0x70) — see pkg_header.h.
		uint8_t hdr[0x80];
		if (FS::Head(path, hdr, sizeof(hdr)) == 0)
			return false;

		PkgLayout layout;
		if (!ParsePkgHeader(hdr, &layout))
			return false;

		const int fd = FS::OpenRead(path);
		if (fd < 0)
			return false;

		FdReadCtx ctx;
		ctx.fd = fd;
		const bool ok = ExtractPkgSfoIcon(FdRangeRead, &ctx, layout, sfo_path, icon_path);

		FS::Close(fd);
		return ok;
	}

	bool ExtractRemotePkg(RemoteClient *client, const std::string &path,
						  const std::string &sfo_path, const std::string &icon_path)
	{
		if (client == nullptr)
			return false;

		uint8_t hdr[0x80];
		if (client->Head(path, hdr, sizeof(hdr)) != 1)
			return false;

		PkgLayout layout;
		if (!ParsePkgHeader(hdr, &layout))
			return false;

		ClientReadCtx ctx;
		ctx.client = client;
		ctx.path = &path;
		return ExtractPkgSfoIcon(ClientRangeRead, &ctx, layout, sfo_path, icon_path);
	}
}
