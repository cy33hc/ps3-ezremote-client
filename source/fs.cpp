#include "fs.h"
#include "activity.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>
// #include <filesystem>

#include <stdio.h>
#include <unistd.h>
#include <vector>
#include <sys/stat.h>
#include "config.h"
#include "util.h"
#include "lang.h"
#include "windows.h"

namespace FS
{
    int hasEndSlash(const char *path)
    {
        return path[strlen(path) - 1] == '/';
    }

    std::string CreateTempFile(const std::string &prefix)
    {
        // Process-wide counter so concurrent staging files never collide; the
        // counter restarts with the process, and a stale file from an earlier
        // run is simply truncated by Create.
        static std::atomic<unsigned long> counter{0};

        const unsigned long seq = ++counter;
        const std::string path = std::string(DATA_PATH) + "/" + prefix + "_" + std::to_string(seq);

        const int fd = Create(path);
        if (fd < 0)
            return std::string();
        Close(fd);
        return path;
    }

    void MkDirs(const std::string &ppath, bool prev)
    {
        std::string path = ppath;
        if (!prev)
        {
            path.push_back('/');
        }
        auto ptr = path.begin();
        while (true)
        {
            ptr = std::find(ptr, path.end(), '/');
            if (ptr == path.end())
                break;

            char last = *ptr;
            *ptr = 0;
            int err = mkdir(path.c_str(), 0777);
            *ptr = last;
            ++ptr;
        }
    }

    void Rm(const std::string &file)
    {
        remove(file.c_str());
    }

    void RmDir(const std::string &path)
    {
        rmdir(path.c_str());
    }

    int64_t GetSize(const std::string &path)
    {
        struct stat file_stat = {0};
        int err = stat(path.c_str(), &file_stat);
        if (err < 0)
        {
            return -1;
        }
        return file_stat.st_size;
    }

    bool FileExists(const std::string &path)
    {
        struct stat file_stat = {0};
        return (stat(path.c_str(), std::addressof(file_stat)) == 0 && S_ISREG(file_stat.st_mode));
    }

    bool FolderExists(const std::string &path)
    {
        struct stat dir_stat = {0};
        return (stat(path.c_str(), &dir_stat) == 0);
    }

    int IsFolder(const std::string &path)
    {
        struct stat dir_stat = {0};
        if (stat(path.c_str(), &dir_stat) != 0)
            return -1;
        if (S_ISDIR(dir_stat.st_mode))
            return 1;
        return 0;
    }
    void Rename(const std::string &from, const std::string &to)
    {
        int res = rename(from.c_str(), to.c_str());
    }

    int Create(const std::string &path)
    {
        return open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }

    int OpenRW(const std::string &path)
    {
        return open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);
    }

    int OpenUpdate(const std::string &path)
    {
        return open(path.c_str(), O_RDWR);
    }

    int OpenRead(const std::string &path)
    {
        return open(path.c_str(), O_RDONLY);
    }

    int Append(const std::string &path)
    {
        return open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
    }

    int64_t Seek(int fd, uint64_t offset)
    {
        return (int64_t)lseek(fd, (off_t)offset, SEEK_SET);
    }

    int Read(int fd, void *buffer, uint32_t size)
    {
        uint8_t *p = static_cast<uint8_t *>(buffer);
        uint32_t total = 0;
        while (total < size)
        {
            const auto n = ::read(fd, p + total, size - total);
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                return -1;
            }
            if (n == 0)
                break;
            total += (uint32_t)n;
        }
        return (int)total;
    }

    int Write(int fd, const void *buffer, uint32_t size)
    {
        const uint8_t *p = static_cast<const uint8_t *>(buffer);
        uint32_t total = 0;
        while (total < size)
        {
            const auto n = ::write(fd, p + total, size - total);
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                return -1;
            }
            if (n == 0)
                break;
            total += (uint32_t)n;
        }
        return (int)total;
    }

    void Close(int fd)
    {
        int err = close(fd);
    }

    std::vector<char> Load(const std::string &path)
    {
        int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0)
            return std::vector<char>(0);
        const auto size = GetSize(path);
        std::vector<char> data(size);

        const int read = Read(fd, data.data(), (uint32_t)data.size());
        close(fd);
        if (read < 0)
            return std::vector<char>(0);

        data.resize(read+1);
        data[data.size()-1]=0;
        return data;
    }

    bool LoadText(std::vector<std::string> *lines, const std::string &path)
    {
        int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0)
            return false;

        lines->clear();

        char buffer[1024];
        int bytes_read;
        std::vector<char> line = std::vector<char>(0);
        do
        {
            bytes_read = Read(fd, buffer, sizeof(buffer));
            if (bytes_read < 0)
            {
                close(fd);
                return false;
            }

            for (int i = 0; i < bytes_read; i++)
            {
                if (buffer[i] != '\r' && buffer[i] != '\n')
                {
                    line.push_back(buffer[i]);
                }
                else
                {
                    lines->push_back(std::string(line.data(), line.size()));
                    line = std::vector<char>(0);
                    if (buffer[i] == '\r' && i + 1 < bytes_read && buffer[i+1] == '\n')
                        i++;
                }
            }
        } while (bytes_read == 1024);
        if (line.size()>0)
            lines->push_back(std::string(line.data(), line.size()));
 
        close(fd);
        if (lines->size() == 0)
            lines->push_back("");
        return true;
    }

    bool SaveText(std::vector<std::string> *lines, const std::string &path)
    {
        int fd = OpenRW(path);
        if (fd < 0)
            return false;

        char nl[1] = {'\n'};
        for (int i=0; i < lines->size(); i++)
        {
            Write(fd, lines->at(i).c_str(), lines->at(i).length());
            Write(fd, nl, 1);
        }

        Close(fd);

        return true;
    }

    bool Save(const std::string &path, const void *data, uint32_t size)
    {
        int fd = Create(path);
        if (fd < 0)
            return false;

        const char *data8 = static_cast<const char *>(data);
        bool ok = true;
        while (size != 0)
        {
            int written = Write(fd, data8, size);
            if (written <= 0)
            {
                ok = false;
                break;
            }
            data8 += written;
            size -= written;
        }
        Close(fd);
        return ok;
    }

    std::vector<DirEntry> ListDir(const std::string &ppath, int *err)
    {
        std::vector<DirEntry> out;
        DirEntry entry;
        std::string path = ppath;

        entry.directory = path;
        entry.name = "..";
        sprintf(entry.display_size, "%s", lang_strings[STR_FOLDER]);
        sprintf(entry.rights, "%s", "rwxrwxrwx");
        entry.path = path;
        entry.file_size = 0;
        entry.isDir = true;
        entry.selectable = false;
        out.push_back(entry);

        DIR *fd = opendir(path.c_str());
        *err = 0;
        if (fd == NULL)
        {
            *err = 1;
            return out;
        }

        while (true)
        {
            struct dirent *dirent;
            DirEntry entry;
            dirent = readdir(fd);
            if (dirent == NULL)
            {
                closedir(fd);
                return out;
            }
            else
            {
                if (strcmp(dirent->d_name, ".") == 0 || strcmp(dirent->d_name, "..") == 0)
                {
                    continue;
                }

                entry.directory = path;
                entry.name = dirent->d_name;
                entry.selectable = true;

                if (hasEndSlash(path.c_str()))
                {
                    entry.path = path + dirent->d_name;
                }
                else
                {
                    entry.path = path + "/" + dirent->d_name;
                }
                struct stat file_stat = {0};
                stat(entry.path.c_str(), &file_stat);
                // Derive the 9-character permission string (rwxrwxrwx) from the
                // stat mode, matching the web UI's expected rights format.
                for (int ri = 0; ri < 9; ri++)
                    entry.rights[ri] = (file_stat.st_mode & (S_IRUSR >> ri)) ? "rwx"[ri % 3] : '-';
                entry.rights[9] = '\0';
                struct tm tm = *localtime(&file_stat.st_mtime);

                /*
                OrbisDateTime gmt;
                OrbisDateTime lt;

                gmt.day = tm.tm_mday;
                gmt.month = tm.tm_mon + 1;
                gmt.year = tm.tm_year + 1900;
                gmt.hour = tm.tm_hour;
                gmt.minute = tm.tm_min;
                gmt.second = tm.tm_sec;

                convertUtcToLocalTime(&gmt, &lt);
                */

                entry.modified.day = tm.tm_mday;
                entry.modified.month = tm.tm_mon + 1;
                entry.modified.year = tm.tm_year + 1900;
                entry.modified.hours = tm.tm_hour;
                entry.modified.minutes = tm.tm_min;
                entry.modified.seconds = tm.tm_sec;
                entry.file_size = file_stat.st_size;
               
                if (dirent->d_type & DT_DIR)
                {
                    entry.isDir = true;
                    entry.file_size = 0;
                    sprintf(entry.display_size, "%s", lang_strings[STR_FOLDER]);
                }
                else
                {
                    if (entry.file_size < 1024)
                    {
                        sprintf(entry.display_size, "%luB", entry.file_size);
                    }
                    else if (entry.file_size < 1024 * 1024)
                    {
                        sprintf(entry.display_size, "%.2fKB", entry.file_size * 1.0f / 1024);
                    }
                    else if (entry.file_size < 1024 * 1024 * 1024)
                    {
                        sprintf(entry.display_size, "%.2fMB", entry.file_size * 1.0f / (1024 * 1024));
                    }
                    else
                    {
                        sprintf(entry.display_size, "%.2fGB", entry.file_size * 1.0f / (1024 * 1024 * 1024));
                    }
                    entry.isDir = false;
                }
                out.push_back(entry);
            }
        }
        closedir(fd);

        return out;
    }

    std::vector<std::string> ListFiles(const std::string &path)
    {
        DIR *fd = opendir(path.c_str());
        if (fd == NULL)
            return std::vector<std::string>(0);

        std::vector<std::string> out;
        while (true)
        {
            struct dirent *dirent;
            dirent = readdir(fd);
            if (dirent == NULL)
            {
                closedir(fd);
                return out;
            }

            if (strcmp(dirent->d_name, ".") == 0 || strcmp(dirent->d_name, "..") == 0)
            {
                continue;
            }

            if (dirent->d_type & DT_DIR)
            {
                std::vector<std::string> files = FS::ListFiles(path + "/" + dirent->d_name);
                for (std::vector<std::string>::iterator it = files.begin(); it != files.end();)
                {
                    out.push_back(std::string(dirent->d_name) + "/" + *it);
                    ++it;
                }
            }
            else
            {
                out.push_back(dirent->d_name);
            }
        }
        closedir(fd);
        return out;
    }

    int RmRecursive(const std::string &path)
    {
        if (Activities::Stopped())
            return 1;

        DIR *dfd = opendir(path.c_str());
        if (dfd != NULL)
        {
            struct dirent *dir = NULL;
            do
            {
                dir = readdir(dfd);
                if (dir == NULL || strcmp(dir->d_name, ".") == 0 || strcmp(dir->d_name, "..") == 0)
                {
                    continue;
                }

                char new_path[512];
                snprintf(new_path, 512, "%s%s%s", path.c_str(), hasEndSlash(path.c_str()) ? "" : "/", dir->d_name);

                if (dir->d_type & DT_DIR)
                {
                    int ret = RmRecursive(new_path);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_DIR_MSG], new_path);
                        closedir(dfd);
                        return ret;
                    }
                }
                else
                {
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETING], new_path);
                    int ret = remove(new_path);
                    if (ret < 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_FILE_MSG], new_path);
                        closedir(dfd);
                        return ret;
                    }
                }
            } while (dir != NULL && !Activities::Stopped());

            closedir(dfd);

            if (Activities::Stopped())
                return 0;

            int ret = rmdir(path.c_str());
            if (ret < 0)
            {
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_DIR_MSG], path.c_str());
                return ret;
            }
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETED], path.c_str());
        }
        else
        {
            int ret = remove(path.c_str());
            if (ret < 0)
            {
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DEL_FILE_MSG], path.c_str());
                return ret;
            }
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETED], path.c_str());
        }

        return 1;
    }

    std::string GetPath(const std::string &ppath1, const std::string &ppath2)
    {
        std::string path1 = ppath1;
        std::string path2 = ppath2;
        path2 = Util::Rtrim(Util::Trim(path2, " "), "/");
        return path1 + "/" + path2;
    }

    int Head(const std::string &path, void *buffer, uint16_t len)
    {
        int file = OpenRead(path);
        if (file < 0)
            return 0;
        int ret = Read(file, buffer, len);
        if (ret != len)
        {
            Close(file);
            return 0;
        }
        Close(file);
        return 1;
    }

    bool Copy(const std::string &from, const std::string &to)
    {
        MkDirs(to, true);
        if (from.compare(to) == 0)
            return true;

        int src = open(from.c_str(), O_RDONLY);
        if (src < 0)
        {
            return false;
        }

        struct stat file_stat = {0};
        if (stat(from.c_str(), &file_stat) != 0)
        {
            close(src);
            return false;
        }

        bytes_to_download = file_stat.st_size;

        int dest = open(to.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (dest < 0)
        {
            close(src);
            return false;
        }

        bytes_transfered = 0;
        prev_tick = Util::GetTick();
        const size_t buf_size = 0x10000;
        unsigned char *buf = new unsigned char[buf_size];

        bool ok = true;
        while (bytes_transfered < bytes_to_download)
        {
            int bytes_read = Read(src, buf, (uint32_t)buf_size);
            if (bytes_read <= 0)
            {
                ok = false;
                break;
            }

            int bytes_written = Write(dest, buf, bytes_read);
            if (bytes_written != bytes_read)
            {
                ok = false;
                break;
            }

            bytes_transfered += bytes_read;
            Activities::ProgressCurrent((uint64_t)bytes_transfered, (uint64_t)bytes_to_download);
        }

        delete[] buf;
        close(src);
        close(dest);
        return ok;
    }

    bool Move(const std::string &from, const std::string &to)
    {
        if (from.compare(to) == 0)
            return true;

        errno = 0;
        int ret = rename(from.c_str(), to.c_str());
        if (ret != 0 && errno == EEXIST)
        {
            // The PS3 filesystem will not rename over an existing file.
            // Drop the destination and retry the rename; falling back to Copy
            // here would copy the whole file and reset the progress bar.
            Rm(to);
            errno = 0;
            ret = rename(from.c_str(), to.c_str());
        }
        if (ret != 0 && errno == EXDEV)
        {
            bool res = Copy(from, to);
            if (res)
                Rm(from);
            else
                return res;
            return true;
        }

        return ret == 0;
    }
}
