#include "engine.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <optional>
#include <set>
#include <system_error>

/**
 * Usings
 */
using kura::Callback;
using kura::Error;
using kura::Options;
using kura::detail::Engine;
using kura::detail::LogFile;
using kura::detail::Segment;
using tsunagi::fs::File;

/**
 * Constants
 */
constexpr std::size_t kMaxChunk = 1024 * 1024 * 1024;

namespace
{
    // The number in a name the store gave a file: exactly so many hex digits and the ending, anything else someone left there is not of the store
    template <typename Number> bool file_number(std::string_view name, std::size_t digits, std::string_view ending, Number &number)
    {
        if (name.size() != digits + ending.size() || !name.ends_with(ending) ||
            !std::ranges::all_of(name.substr(0, digits), [](char letter) { return std::isxdigit(static_cast<unsigned char>(letter)) != 0; }))
        {
            return false;
        }

        auto [end, problem] = std::from_chars(name.data(), name.data() + digits, number, 16);

        return problem == std::errc() && end == name.data() + digits;
    }

    // Get the files in a folder whose names the store gave, a symlink with such a name is not one of them
    template <typename Number> bool list_files(const std::string &folder, std::size_t digits, std::string_view ending, std::vector<std::pair<Number, std::string>> &files)
    {
        std::error_code error;
        std::filesystem::directory_iterator entry(folder, error);

        while (!error && entry != std::filesystem::directory_iterator())
        {
            std::string name = entry->path().filename().string();
            Number number = 0;
            std::error_code gone; // A file that isn't there anymore has no status, it is skipped

            if (file_number(name, digits, ending, number) && std::filesystem::is_regular_file(entry->symlink_status(gone)))
            {
                files.emplace_back(number, entry->path().string());
            }

            entry.increment(error);
        }

        std::ranges::sort(files);

        return !error;
    }

    // Get the size of an open file, empty if it isn't a real file
    std::optional<uint64_t> size_of(const File &file)
    {
        struct stat status = {};

        if (::fstat(file.fd(), &status) != 0 || !S_ISREG(status.st_mode))
        {
            return std::nullopt;
        }

        return static_cast<uint64_t>(status.st_size);
    }
} // namespace

namespace kura::detail
{
    // Opening is a chain of steps on one loop, this keeps what they share
    struct OpenTask : std::enable_shared_from_this<OpenTask>
    {
        tsunagi::Loop *loop;
        std::shared_ptr<Engine> engine;
        Callback<std::shared_ptr<Engine>> callback;
        std::vector<std::pair<uint32_t, std::string>> segments;
        std::vector<std::pair<uint64_t, std::string>> logs;
        bool has_snapshot = false;
        std::set<uint32_t> repaired;
        std::shared_ptr<std::string> log; // The one that is being read, the repairs point into it

        void fail(Error error)
        {
            auto finished = std::move(callback);
            finished(std::unexpected(error));
        }

        // Folders first, a missing one is created
        void make_folders(std::vector<std::string> paths)
        {
            if (paths.empty())
            {
                open_folders();
                return;
            }

            std::string path = paths.front();

            paths.erase(paths.begin());

            tsunagi::fs::make_directory(*loop, path, [self = shared_from_this(), paths](tsunagi::fs::DoneResult made)
            {
                if (!made && made.error() != std::errc::file_exists)
                {
                    self->fail(Error::Io);
                    return;
                }

                self->make_folders(paths);
            });
        }

        // Their FDs sync the names of new files
        void open_folders()
        {
            const std::string &root = engine->options_.path;

            open_folder(root, [](Engine &engine, File file) { engine.root_folder_ = std::make_unique<File>(std::move(file)); }, [self = shared_from_this(), root]
            {
                self->open_folder(root + "/data", [](Engine &engine, File file) { engine.data_folder_ = std::make_unique<File>(std::move(file)); }, [self, root]
                {
                    self->open_folder(root + "/log", [](Engine &engine, File file) { engine.log_folder_ = std::make_unique<File>(std::move(file)); }, [self] { self->list(); });
                });
            });
        }

        void open_folder(const std::string &path, void (*keep)(Engine &, File), std::function<void()> next)
        {
            File::open(*loop, path, {.directory = true}, [self = shared_from_this(), keep, next](tsunagi::fs::OpenResult opened)
            {
                if (!opened)
                {
                    self->fail(Error::Io);
                    return;
                }

                keep(*self->engine, std::move(*opened));
                next();
            });
        }

        // The ring has no call that lists a folder, so this one step is a plain call
        void list()
        {
            std::error_code error;
            const std::string &root = engine->options_.path;

            if (!list_files(root + "/data", 8, ".seg", segments) || !list_files(root + "/log", 16, ".log", logs))
            {
                fail(Error::Io);
                return;
            }

            auto snapshot = std::filesystem::symlink_status(root + "/snapshot", error);

            has_snapshot = std::filesystem::exists(snapshot);

            // Starting without it would show a store that lost everything the snapshot covers
            if (snapshot.type() == std::filesystem::file_type::none || (has_snapshot && !std::filesystem::is_regular_file(snapshot)))
            {
                fail(Error::Corrupt);
                return;
            }

            // A snapshot that was never renamed is only a half written file
            std::filesystem::remove(root + "/snapshot.tmp", error);

            open_segments(0);
        }

        // Segments come before the records, the records count the live bytes in them
        void open_segments(std::size_t index)
        {
            if (index == segments.size())
            {
                read_snapshot();
                return;
            }

            auto [id, path] = segments[index];

            File::open(*loop, path, {.read = true, .write = true, .no_follow = true}, [self = shared_from_this(), index, id, path](tsunagi::fs::OpenResult opened)
            {
                auto size = opened ? size_of(*opened) : std::nullopt;

                if (!size)
                {
                    self->fail(Error::Io);
                    return;
                }

                auto segment = std::make_shared<Segment>(Segment{id, path, std::move(*opened), *size});

                {
                    std::scoped_lock lock(self->engine->mutex_);

                    self->engine->segments_.emplace(id, segment);
                    self->engine->next_segment_ = std::max(self->engine->next_segment_, id + 1);
                }

                self->open_segments(index + 1);
            });
        }

        void read_snapshot()
        {
            if (!has_snapshot)
            {
                read_logs(0);
                return;
            }

            read_whole(engine->options_.path + "/snapshot", [self = shared_from_this()](std::shared_ptr<std::string> bytes, File)
            {
                bool ok = false;

                {
                    std::scoped_lock lock(self->engine->mutex_);

                    ok = self->engine->decode_snapshot(*bytes);
                }

                // A snapshot is renamed into place only after it is on the disk, a broken one means a broken disk
                if (!ok)
                {
                    self->fail(Error::Corrupt);
                    return;
                }

                self->read_logs(0);
            });
        }

        void read_logs(std::size_t index)
        {
            if (index == logs.size())
            {
                sync_repaired();
                return;
            }

            auto [number, path] = logs[index];

            read_whole(path, [self = shared_from_this(), index, number, path](std::shared_ptr<std::string> bytes, File file)
            {
                auto log = std::make_shared<LogFile>(LogFile{number, path, std::move(file), bytes->size()});
                bool ok = false;

                {
                    std::scoped_lock lock(self->engine->mutex_);

                    ok = self->engine->replay(*bytes, *log);
                    self->engine->logs_.push_back(log);
                    self->engine->next_log_ = std::max(self->engine->next_log_, number + 1);
                }

                if (!ok)
                {
                    self->fail(Error::Corrupt);
                    return;
                }

                self->log = std::move(bytes);
                self->repair(0, index);
            });
        }

        // Small objects carry their chunk in the log, after a power cut the segment may have lost it
        // Writing the same bytes again costs little and never hurts, the segments are synced before new work starts
        // It goes log by log, so only one of them is in memory at a time
        void repair(std::size_t index, std::size_t log_index)
        {
            std::vector<Repair> &repairs = engine->repairs_;

            // Compaction removed the segment of some, a later record points the object to its copy
            while (index < repairs.size() && !engine->segments_.contains(repairs[index].segment))
            {
                index++;
            }

            if (index == repairs.size())
            {
                repairs.clear();
                log.reset();
                read_logs(log_index + 1);
                return;
            }

            auto target = engine->segments_.at(repairs[index].segment);
            auto file = std::make_shared<File>(*loop, target->file.fd(), false);

            file->write(repairs[index].offset, repairs[index].bytes, [self = shared_from_this(), file, target, index, log_index](tsunagi::fs::IoResult written)
            {
                if (!written)
                {
                    self->fail(Error::Io);
                    return;
                }

                const Repair &done = self->engine->repairs_[index];

                target->size = std::max(target->size, done.offset + done.bytes.size());
                self->repaired.insert(target->id);
                self->repair(index + 1, log_index);
            });
        }

        void sync_repaired()
        {
            if (repaired.empty())
            {
                start_log();
                return;
            }

            uint32_t id = *repaired.begin();
            auto file = std::make_shared<File>(*loop, engine->segments_.at(id)->file.fd(), false);

            repaired.erase(repaired.begin());

            file->sync([self = shared_from_this(), file](tsunagi::fs::DoneResult synced)
            {
                if (!synced)
                {
                    self->fail(Error::Io);
                    return;
                }

                self->sync_repaired();
            });
        }

        // Old logs are never written again, a torn end stays where it is and the replay stops before it every time
        void start_log()
        {
            {
                std::scoped_lock lock(engine->mutex_);

                engine->changes_floor_ = std::max(engine->changes_floor_, engine->snapshot_sequence_);
            }

            engine->open_log(*loop, [self = shared_from_this()](bool ok)
            {
                if (!ok)
                {
                    self->fail(Error::Io);
                    return;
                }

                auto finished = std::move(self->callback);
                finished(self->engine);
            });
        }

        void read_whole(const std::string &path, std::function<void(std::shared_ptr<std::string>, File)> next)
        {
            File::open(*loop, path, {.no_follow = true}, [self = shared_from_this(), next](tsunagi::fs::OpenResult opened)
            {
                auto size = opened ? size_of(*opened) : std::nullopt;

                if (!size)
                {
                    self->fail(Error::Io);
                    return;
                }

                auto file = std::make_shared<File>(std::move(*opened));
                auto bytes = std::make_shared<std::string>(*size, '\0');

                file->read(0, *bytes, [self, file, bytes, next](tsunagi::fs::IoResult read)
                {
                    if (!read || *read != bytes->size())
                    {
                        self->fail(Error::Io);
                        return;
                    }

                    next(bytes, std::move(*file));
                });
            });
        }
    };
} // namespace kura::detail

/**
 * Open the folder and read what is there
 */
void Engine::open(tsunagi::Loop &loop, Options options, Callback<std::shared_ptr<Engine>> callback)
{
    if (options.path.empty() || options.chunk_size == 0 || options.chunk_size > kMaxChunk || options.segment_size < options.chunk_size + kChunkHeader)
    {
        callback(std::unexpected(Error::InvalidName));
        return;
    }

    while (options.path.size() > 1 && options.path.back() == '/')
    {
        options.path.pop_back();
    }

    auto task = std::make_shared<OpenTask>();
    std::string root = options.path;

    task->loop = &loop;
    task->engine = std::make_shared<Engine>(std::move(options));
    task->callback = std::move(callback);
    task->make_folders({root, root + "/data", root + "/log"});
}
