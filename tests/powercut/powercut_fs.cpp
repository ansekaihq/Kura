// A file system that acts like the page cache in front of a disk, so a power cut can be tried without root
// Only what was fsynced is on the "disk", a dir entry only after its folder was fsynced
// Unmounting is the power cut: a random part of the writes after the last fsync of a file survives, the rest is lost
// Usage: powercut_fs <state folder> <seed> <mount point> [fuse options], the state folder is read at mount and written at the cut
// With POWERCUT_FAIL_SYNC=n the n-th fsync of a file fails like Linux fails one: its writes stay readable but never reach the disk,
// and the next fsync of the file says yes

#define FUSE_USE_VERSION 31

#include <fuse3/fuse.h>

#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

namespace
{
    struct Write
    {
        bool truncate = false;
        off_t offset = 0;
        std::string bytes; // Empty with truncate, offset is then the new size
    };

    struct Node
    {
        bool folder = false;
        std::string data;           // What a reader sees now
        std::string durable;        // What the disk has
        std::vector<Write> pending; // Writes after the last fsync, in order
    };

    using NodePtr = std::shared_ptr<Node>;

    std::mutex mutex;
    std::map<std::string, NodePtr> live;    // Names a reader sees now
    std::map<std::string, NodePtr> durable; // Names the disk has
    std::map<uint64_t, NodePtr> handles;
    uint64_t next_handle = 1;
    std::string state;
    std::mt19937_64 dice;
    long fail_at = 0; // The fsync that fails, 0 for none
    long syncs = 0;

    std::string parent_of(const std::string &path)
    {
        std::size_t slash = path.rfind('/');

        return slash == 0 ? "/" : path.substr(0, slash);
    }

    NodePtr find(const char *path, fuse_file_info *info)
    {
        if (info != nullptr && info->fh != 0)
        {
            auto handle = handles.find(info->fh);

            if (handle != handles.end())
            {
                return handle->second;
            }
        }

        if (path == nullptr)
        {
            return nullptr;
        }

        auto node = live.find(path);

        return node == live.end() ? nullptr : node->second;
    }

    uint64_t remember(const NodePtr &node)
    {
        handles[next_handle] = node;

        return next_handle++;
    }

    void write_into(std::string &data, off_t offset, std::string_view bytes)
    {
        if (data.size() < static_cast<std::size_t>(offset) + bytes.size())
        {
            data.resize(static_cast<std::size_t>(offset) + bytes.size(), '\0');
        }

        std::memcpy(data.data() + offset, bytes.data(), bytes.size());
    }

    // Read what is in the state folder, all of it was on the disk before
    void load(const std::string &folder)
    {
        auto root = std::make_shared<Node>();

        root->folder = true;
        live["/"] = durable["/"] = root;

        for (const auto &entry : std::filesystem::recursive_directory_iterator(folder))
        {
            std::string path = "/" + std::filesystem::relative(entry.path(), folder).string();
            auto node = std::make_shared<Node>();

            node->folder = entry.is_directory();

            if (!node->folder)
            {
                std::ifstream file(entry.path(), std::ios::binary);

                node->data.assign(std::istreambuf_iterator<char>(file), {});
                node->durable = node->data;
            }

            live[path] = durable[path] = node;
        }
    }

    // The power cut, every file keeps its fsynced bytes and a random part of what came after
    void cut()
    {
        std::filesystem::remove_all(state);
        std::filesystem::create_directories(state);

        for (const auto &[path, node] : durable)
        {
            std::string target = state + path;

            if (node->folder)
            {
                std::filesystem::create_directories(target);
                continue;
            }

            std::string bytes = node->durable;

            for (const Write &write : node->pending)
            {
                // Blocks reach the disk in any order, so each one decides for itself
                if (dice() % 2 == 0)
                {
                    continue;
                }

                if (write.truncate)
                {
                    bytes.resize(static_cast<std::size_t>(write.offset), '\0');
                }
                else
                {
                    for (std::size_t done = 0; done < write.bytes.size(); done += 4096)
                    {
                        if (dice() % 4 != 0)
                        {
                            write_into(bytes, write.offset + static_cast<off_t>(done), std::string_view(write.bytes).substr(done, 4096));
                        }
                    }
                }
            }

            std::filesystem::create_directories(std::filesystem::path(target).parent_path());
            std::ofstream file(target, std::ios::binary | std::ios::trunc);

            file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
    }

    void *start(fuse_conn_info *, fuse_config *config)
    {
        config->nullpath_ok = 0; // A folder sync needs its path
        config->hard_remove = 1;
        config->direct_io = 1;
        config->attr_timeout = 0;
        config->entry_timeout = 0;
        config->negative_timeout = 0;

        return nullptr;
    }

    void stop(void *)
    {
        std::scoped_lock lock(mutex);

        cut();
    }

    int getattr(const char *path, struct stat *status, fuse_file_info *info)
    {
        std::scoped_lock lock(mutex);
        NodePtr node = find(path, info);

        if (!node)
        {
            return -ENOENT;
        }

        std::memset(status, 0, sizeof(*status));
        status->st_mode = node->folder ? S_IFDIR | 0755 : S_IFREG | 0644;
        status->st_nlink = node->folder ? 2 : 1;
        status->st_size = static_cast<off_t>(node->data.size());
        status->st_uid = getuid();
        status->st_gid = getgid();
        status->st_blksize = 4096;
        status->st_blocks = (status->st_size + 511) / 512;

        return 0;
    }

    int readdir(const char *path, void *buffer, fuse_fill_dir_t fill, off_t, fuse_file_info *, fuse_readdir_flags)
    {
        std::scoped_lock lock(mutex);
        std::string folder = path;

        fill(buffer, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
        fill(buffer, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));

        for (const auto &[name, node] : live)
        {
            if (name != "/" && parent_of(name) == folder)
            {
                fill(buffer, name.substr(name.rfind('/') + 1).c_str(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
            }
        }

        return 0;
    }

    int make_folder(const char *path, mode_t)
    {
        std::scoped_lock lock(mutex);

        if (live.contains(path))
        {
            return -EEXIST;
        }

        auto node = std::make_shared<Node>();

        node->folder = true;
        live[path] = node;

        return 0;
    }

    int create(const char *path, mode_t, fuse_file_info *info)
    {
        std::scoped_lock lock(mutex);
        auto node = live.find(path);

        if (node == live.end())
        {
            node = live.emplace(path, std::make_shared<Node>()).first;
        }
        else if ((info->flags & O_EXCL) != 0)
        {
            return -EEXIST;
        }

        info->fh = remember(node->second);

        return 0;
    }

    int open(const char *path, fuse_file_info *info)
    {
        std::scoped_lock lock(mutex);
        auto node = live.find(path);

        if (node == live.end())
        {
            return -ENOENT;
        }

        if ((info->flags & O_TRUNC) != 0 && !node->second->folder)
        {
            node->second->data.clear();
            node->second->pending.push_back({true, 0, {}});
        }

        info->fh = remember(node->second);

        return 0;
    }

    int release(const char *, fuse_file_info *info)
    {
        std::scoped_lock lock(mutex);

        handles.erase(info->fh);

        return 0;
    }

    int read(const char *path, char *buffer, std::size_t size, off_t offset, fuse_file_info *info)
    {
        std::scoped_lock lock(mutex);
        NodePtr node = find(path, info);

        if (!node)
        {
            return -ENOENT;
        }

        if (static_cast<std::size_t>(offset) >= node->data.size())
        {
            return 0;
        }

        std::size_t count = std::min(size, node->data.size() - static_cast<std::size_t>(offset));

        std::memcpy(buffer, node->data.data() + offset, count);

        return static_cast<int>(count);
    }

    int write(const char *path, const char *buffer, std::size_t size, off_t offset, fuse_file_info *info)
    {
        std::scoped_lock lock(mutex);
        NodePtr node = find(path, info);

        if (!node)
        {
            return -ENOENT;
        }

        write_into(node->data, offset, std::string_view(buffer, size));
        node->pending.push_back({false, offset, std::string(buffer, size)});

        return static_cast<int>(size);
    }

    int truncate(const char *path, off_t size, fuse_file_info *info)
    {
        std::scoped_lock lock(mutex);
        NodePtr node = find(path, info);

        if (!node)
        {
            return -ENOENT;
        }

        node->data.resize(static_cast<std::size_t>(size), '\0');
        node->pending.push_back({true, size, {}});

        return 0;
    }

    int sync(const char *path, int, fuse_file_info *info)
    {
        std::scoped_lock lock(mutex);
        NodePtr node = find(path, info);

        if (!node)
        {
            return -ENOENT;
        }

        // The kernel marks the pages clean after the error: what was waiting is lost at the cut, a reader still sees it
        if (fail_at > 0 && ++syncs == fail_at)
        {
            node->pending.clear();
            return -EIO;
        }

        // Only the writes that waited reach the disk: the pages of a failed fsync stay in memory but are never written again
        for (const Write &waiting : node->pending)
        {
            if (waiting.truncate)
            {
                node->durable.resize(static_cast<std::size_t>(waiting.offset), '\0');
            }
            else
            {
                write_into(node->durable, waiting.offset, waiting.bytes);
            }
        }

        node->pending.clear();

        return 0;
    }

    // The names in this folder reach the disk, the files keep whatever bytes they have there
    int sync_folder(const char *path, int, fuse_file_info *)
    {
        if (path == nullptr)
        {
            return -EINVAL;
        }

        std::scoped_lock lock(mutex);
        std::string folder = path;

        std::erase_if(durable, [&folder](const auto &entry) { return entry.first != "/" && parent_of(entry.first) == folder; });

        for (const auto &[name, node] : live)
        {
            if (name != "/" && parent_of(name) == folder)
            {
                durable[name] = node;
            }
        }

        return 0;
    }

    int remove_file(const char *path)
    {
        std::scoped_lock lock(mutex);

        return live.erase(path) == 1 ? 0 : -ENOENT;
    }

    int remove_folder(const char *path)
    {
        std::scoped_lock lock(mutex);

        return live.erase(path) == 1 ? 0 : -ENOENT;
    }

    int rename(const char *from, const char *to, unsigned int)
    {
        std::scoped_lock lock(mutex);
        auto node = live.find(from);

        if (node == live.end())
        {
            return -ENOENT;
        }

        NodePtr moved = node->second;

        live.erase(node);
        live[to] = moved;

        return 0;
    }

    int statfs(const char *, struct statvfs *status)
    {
        std::memset(status, 0, sizeof(*status));
        status->f_bsize = 4096;
        status->f_frsize = 4096;
        status->f_blocks = 1 << 24;
        status->f_bfree = 1 << 23;
        status->f_bavail = 1 << 23;
        status->f_namemax = 255;

        return 0;
    }

    int set_times(const char *, const timespec *, fuse_file_info *)
    {
        return 0;
    }

    int fallocate(const char *path, int mode, off_t offset, off_t length, fuse_file_info *info)
    {
        std::scoped_lock lock(mutex);
        NodePtr node = find(path, info);

        if (!node)
        {
            return -ENOENT;
        }

        if (mode == 0 && node->data.size() < static_cast<std::size_t>(offset + length))
        {
            node->data.resize(static_cast<std::size_t>(offset + length), '\0');
            node->pending.push_back({true, offset + length, {}});
        }

        return 0;
    }
} // namespace

int main(int argc, char **argv)
{
    if (argc < 4)
    {
        std::fprintf(stderr, "usage: %s <state folder> <seed> <mount point> [fuse options]\n", argv[0]);
        return 1;
    }

    state = std::filesystem::absolute(argv[1]).string();
    dice.seed(std::stoull(argv[2]));

    if (const char *failing = std::getenv("POWERCUT_FAIL_SYNC"))
    {
        fail_at = std::atol(failing);
    }
    std::filesystem::create_directories(state);
    load(state);

    fuse_operations operations{};

    operations.init = start;
    operations.destroy = stop;
    operations.getattr = getattr;
    operations.readdir = readdir;
    operations.mkdir = make_folder;
    operations.create = create;
    operations.open = open;
    operations.release = release;
    operations.read = read;
    operations.write = write;
    operations.truncate = truncate;
    operations.fsync = sync;
    operations.fsyncdir = sync_folder;
    operations.unlink = remove_file;
    operations.rmdir = remove_folder;
    operations.rename = rename;
    operations.statfs = statfs;
    operations.utimens = set_times;
    operations.fallocate = fallocate;

    // The first two arguments are ours, fuse gets the program name and the rest
    std::vector<char *> fuse_arguments = {argv[0]};

    for (int index = 3; index < argc; index++)
    {
        fuse_arguments.push_back(argv[index]);
    }

    return fuse_main(static_cast<int>(fuse_arguments.size()), fuse_arguments.data(), &operations, nullptr);
}
