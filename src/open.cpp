#include "engine.hpp"

#include <algorithm>
#include <filesystem>
#include <set>
#include <system_error>

/**
 * Usings
 */
using kakuhou::Callback;
using kakuhou::Error;
using kakuhou::Options;
using kakuhou::detail::Engine;
using kakuhou::detail::LogFile;
using kakuhou::detail::Segment;
using kagune::fs::File;

namespace kakuhou::detail
{
    // Opening is a chain of steps on one loop, this keeps what they share
    struct OpenTask : std::enable_shared_from_this<OpenTask>
    {
        kagune::Loop *loop;
        std::shared_ptr<Engine> engine;
        Callback<std::shared_ptr<Engine>> callback;
        std::vector<std::pair<uint32_t, std::string>> segments;
        std::vector<std::pair<uint64_t, std::string>> logs;
        bool has_snapshot = false;
        std::set<uint32_t> repaired;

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

            kagune::fs::make_directory(*loop, path, [self = shared_from_this(), paths](kagune::fs::DoneResult made)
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
            File::open(*loop, path, {.directory = true}, [self = shared_from_this(), keep, next](kagune::fs::OpenResult opened)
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

            for (const auto &entry : std::filesystem::directory_iterator(root + "/data", error))
            {
                std::string name = entry.path().filename().string();

                if (name.ends_with(".seg") && name.size() == 12)
                {
                    segments.emplace_back(static_cast<uint32_t>(std::stoul(name.substr(0, 8), nullptr, 16)), entry.path().string());
                }
            }

            for (const auto &entry : std::filesystem::directory_iterator(root + "/log", error))
            {
                std::string name = entry.path().filename().string();

                if (name.ends_with(".log") && name.size() == 20)
                {
                    logs.emplace_back(std::stoull(name.substr(0, 16), nullptr, 16), entry.path().string());
                }
            }

            if (error)
            {
                fail(Error::Io);
                return;
            }

            has_snapshot = std::filesystem::exists(root + "/snapshot", error);

            std::ranges::sort(segments);
            std::ranges::sort(logs);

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

            kagune::fs::status(*loop, path, [self = shared_from_this(), index, id, path](kagune::fs::StatusResult status)
            {
                if (!status)
                {
                    self->fail(Error::Io);
                    return;
                }

                File::open(*self->loop, path, {.read = true, .write = true}, [self, index, id, path, size = status->size](kagune::fs::OpenResult opened)
                {
                    if (!opened)
                    {
                        self->fail(Error::Io);
                        return;
                    }

                    auto segment = std::make_shared<Segment>(Segment{id, path, std::move(*opened), size});

                    {
                        std::scoped_lock lock(self->engine->mutex_);

                        self->engine->segments_.emplace(id, segment);
                        self->engine->next_segment_ = std::max(self->engine->next_segment_, id + 1);
                    }

                    self->open_segments(index + 1);
                });
            });
        }

        void read_snapshot()
        {
            if (!has_snapshot)
            {
                read_logs(0);
                return;
            }

            read_whole(engine->options_.path + "/snapshot", [self = shared_from_this()](std::string bytes)
            {
                bool ok = false;

                {
                    std::scoped_lock lock(self->engine->mutex_);

                    ok = self->engine->decode_snapshot(bytes);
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
                repair(0);
                return;
            }

            auto [number, path] = logs[index];

            read_whole(path, [self = shared_from_this(), index, number, path](std::string bytes)
            {
                File::open(*self->loop, path, {.read = true, .write = true}, [self, index, number, path, bytes = std::move(bytes)](kagune::fs::OpenResult opened)
                {
                    if (!opened)
                    {
                        self->fail(Error::Io);
                        return;
                    }

                    auto log = std::make_shared<LogFile>(LogFile{number, path, std::move(*opened), bytes.size()});

                    {
                        std::scoped_lock lock(self->engine->mutex_);

                        self->engine->replay(bytes, *log);
                        self->engine->logs_.push_back(log);
                        self->engine->next_log_ = std::max(self->engine->next_log_, number + 1);
                    }

                    self->read_logs(index + 1);
                });
            });
        }

        // Small objects carry their chunk in the log, after a power cut the segment may have lost it
        // Writing the same bytes again costs little and never hurts, the segments are synced before new work starts
        void repair(std::size_t index)
        {
            std::vector<Repair> &repairs = engine->repairs_;

            if (index == repairs.size())
            {
                sync_repaired();
                return;
            }

            auto segment = engine->segments_.find(repairs[index].segment);

            // Compaction removed the segment, a later record points the object to its copy
            if (segment == engine->segments_.end())
            {
                repair(index + 1);
                return;
            }

            auto file = std::make_shared<File>(*loop, segment->second->file.fd(), false);
            auto target = segment->second;

            file->write(repairs[index].offset, repairs[index].bytes, [self = shared_from_this(), file, target, index](kagune::fs::IoResult written)
            {
                if (!written)
                {
                    self->fail(Error::Io);
                    return;
                }

                const Repair &done = self->engine->repairs_[index];

                target->size = std::max(target->size, done.offset + done.bytes.size());
                self->repaired.insert(target->id);
                self->repair(index + 1);
            });
        }

        void sync_repaired()
        {
            engine->repairs_.clear();
            engine->repairs_.shrink_to_fit();

            if (repaired.empty())
            {
                start_log();
                return;
            }

            uint32_t id = *repaired.begin();
            auto file = std::make_shared<File>(*loop, engine->segments_.at(id)->file.fd(), false);

            repaired.erase(repaired.begin());

            file->sync([self = shared_from_this(), file](kagune::fs::DoneResult synced)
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

        void read_whole(const std::string &path, std::function<void(std::string)> next)
        {
            kagune::fs::status(*loop, path, [self = shared_from_this(), path, next](kagune::fs::StatusResult status)
            {
                if (!status)
                {
                    self->fail(Error::Io);
                    return;
                }

                File::open(*self->loop, path, {}, [self, next, size = status->size](kagune::fs::OpenResult opened)
                {
                    if (!opened)
                    {
                        self->fail(Error::Io);
                        return;
                    }

                    auto file = std::make_shared<File>(std::move(*opened));
                    auto bytes = std::make_shared<std::string>(size, '\0');

                    file->read(0, *bytes, [self, file, bytes, next](kagune::fs::IoResult read)
                    {
                        if (!read || *read != bytes->size())
                        {
                            self->fail(Error::Io);
                            return;
                        }

                        next(std::move(*bytes));
                    });
                });
            });
        }
    };
} // namespace kakuhou::detail

/**
 * Open the folder and read what is there
 */
void Engine::open(kagune::Loop &loop, Options options, Callback<std::shared_ptr<Engine>> callback)
{
    if (options.path.empty() || options.chunk_size == 0 || options.segment_size < options.chunk_size + kChunkHeader)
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
