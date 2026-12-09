// SPDX-License-Identifier: MIT
#include "gpucopy.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <set>
#include <thread>
#include <type_traits>

#include <dlfcn.h>
#include <unistd.h>

#include <mxl-gpu/gpu.h>
#include <mxl/time.h>

#include "util/logging.hpp"
#include "util/threading.hpp"

namespace mxldl::mxlbridge
{
    namespace
    {
        // Recorders ask for 15 slots (300 ms at 50 Hz); growing a running ring
        // costs its readers a few grains, so the copy starts with 16.
        constexpr std::uint32_t kSlots = 16;
        constexpr std::uint32_t kMaxSlots = 64;
        // Waiting for an agent that fills the copy to let go (it polls every
        // ~100 ms), on the setup thread; tried again after kRetry.
        constexpr std::uint64_t kLockTimeoutNs = 2'000'000'000ULL;
        constexpr auto kRetry = std::chrono::seconds(1);
        // Readers probed (a flock probe) this often: a new reader gets the
        // copy within this; nobody reading costs no PCIe.
        constexpr auto kTick = std::chrono::milliseconds(50);
        constexpr auto kWantedEvery = std::chrono::milliseconds(500);
        constexpr auto kStatusEvery = std::chrono::seconds(1);

        // libmxl-gpu, loaded at run time (0.3: the uploader).
        struct Api
        {
            decltype(&mxlGpuStatusName) statusName = nullptr;
            decltype(&mxlGpuCreateWriter) createWriter = nullptr;
            decltype(&mxlGpuWriterBeginGrain) beginGrain = nullptr;
            decltype(&mxlGpuWriterCommitGrain) commitGrain = nullptr;
            decltype(&mxlGpuWriterHeartbeat) heartbeat = nullptr;
            decltype(&mxlGpuWriterHasReaders) hasReaders = nullptr;
            decltype(&mxlGpuWriterGeneration) generation = nullptr;
            decltype(&mxlGpuWriterWantedSlots) writerWantedSlots = nullptr;
            decltype(&mxlGpuWantedSlots) wantedSlots = nullptr;
            decltype(&mxlGpuReleaseWriter) releaseWriter = nullptr;
            decltype(&mxlGpuCudaOrdinal) cudaOrdinal = nullptr;
            decltype(&mxlGpuCudaUuid) cudaUuid = nullptr;
            decltype(&mxlGpuCudaAllocate) cudaAllocate = nullptr;
            decltype(&mxlGpuCudaFree) cudaFree = nullptr;
            decltype(&mxlGpuCudaCreateUploader) createUploader = nullptr;
            decltype(&mxlGpuCudaRegisterHost) registerHost = nullptr;
            decltype(&mxlGpuCudaUpload) upload = nullptr;
            decltype(&mxlGpuCudaReleaseUploader) releaseUploader = nullptr;
            std::string missing;
            bool ok = false;

            Api()
            {
                void* lib = nullptr;
                for (char const* name : {"libmxl-gpu.so.0", "libmxl-gpu.so"})
                {
                    if ((lib = ::dlopen(name, RTLD_NOW | RTLD_LOCAL)) != nullptr)
                    {
                        break;
                    }
                }
                if (lib == nullptr)
                {
                    missing = "no_libmxl_gpu";
                    return;
                }
                auto load = [&](auto& fn, char const* name) {
                    fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(::dlsym(lib, name));
                    if (fn == nullptr && missing.empty())
                    {
                        missing = std::string("libmxl_gpu_without_") + name;
                    }
                };
                load(statusName, "mxlGpuStatusName");
                load(createWriter, "mxlGpuCreateWriter");
                load(beginGrain, "mxlGpuWriterBeginGrain");
                load(commitGrain, "mxlGpuWriterCommitGrain");
                load(heartbeat, "mxlGpuWriterHeartbeat");
                load(hasReaders, "mxlGpuWriterHasReaders");
                load(generation, "mxlGpuWriterGeneration");
                load(writerWantedSlots, "mxlGpuWriterWantedSlots");
                load(wantedSlots, "mxlGpuWantedSlots");
                load(releaseWriter, "mxlGpuReleaseWriter");
                load(cudaOrdinal, "mxlGpuCudaOrdinal");
                load(cudaUuid, "mxlGpuCudaUuid");
                load(cudaAllocate, "mxlGpuCudaAllocate");
                load(cudaFree, "mxlGpuCudaFree");
                load(createUploader, "mxlGpuCudaCreateUploader");
                load(registerHost, "mxlGpuCudaRegisterHost");
                load(upload, "mxlGpuCudaUpload");
                load(releaseUploader, "mxlGpuCudaReleaseUploader");
                ok = missing.empty();
            }
        };

        Api const& api()
        {
            static Api const loaded;
            return loaded;
        }

        double smooth(double average, double sample)
        {
            return average == 0 ? sample : average * 0.9 + sample * 0.1;
        }

        int hexValue(char c)
        {
            if (c >= '0' && c <= '9')
            {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f')
            {
                return c - 'a' + 10;
            }
            if (c >= 'A' && c <= 'F')
            {
                return c - 'A' + 10;
            }
            return -1;
        }

        char const* name(mxlGpuStatus s)
        {
            return api().statusName != nullptr ? api().statusName(s) : "?";
        }
    }

    std::optional<GpuSelector> parseGpuSelector(std::string const& text)
    {
        GpuSelector sel;
        if (text.empty() || text == "off" || text == "false")
        {
            return sel;
        }
        if (text == "auto")
        {
            sel.kind = GpuSelector::Kind::Auto;
            return sel;
        }
        if (text.size() <= 2 && text.find_first_not_of("0123456789") == std::string::npos)
        {
            int const n = std::stoi(text);
            if (n > 63)
            {
                return std::nullopt;
            }
            sel.kind = GpuSelector::Kind::Ordinal;
            sel.ordinal = n;
            return sel;
        }
        std::string hex = text;
        if (hex.rfind("GPU-", 0) == 0 || hex.rfind("gpu-", 0) == 0)
        {
            hex = hex.substr(4);
        }
        std::string digits;
        for (char c : hex)
        {
            if (c == '-')
            {
                continue;
            }
            if (hexValue(c) < 0)
            {
                return std::nullopt;
            }
            digits += c;
        }
        if (digits.size() != 32)
        {
            return std::nullopt;
        }
        sel.kind = GpuSelector::Kind::Uuid;
        for (std::size_t i = 0; i < 16; ++i)
        {
            sel.uuid[i] = static_cast<std::uint8_t>(hexValue(digits[2 * i]) * 16 + hexValue(digits[2 * i + 1]));
        }
        return sel;
    }

    std::string gpuUuidString(std::array<std::uint8_t, 16> const& u)
    {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "GPU-%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2], u[3], u[4], u[5],
            u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
        return buf;
    }

    std::string gpuCopyJson(GpuCopyView const& v)
    {
        auto num = [](double d) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.3f", d);
            return std::string(buf);
        };
        std::string o = "{\"state\":\"" + log::jsonEscape(v.state) + "\"";
        o += ",\"reason\":\"" + log::jsonEscape(v.reason) + "\"";
        o += ",\"gpu\":" + (v.gpu >= 0 ? std::to_string(v.gpu) : std::string("null"));
        o += ",\"gpu_uuid\":" + (v.gpuUuid.empty() ? std::string("null") : "\"" + v.gpuUuid + "\"");
        o += ",\"slots\":" + std::to_string(v.slots);
        o += ",\"generation\":" + std::to_string(v.generation);
        o += std::string(",\"readers\":") + (v.readers ? "true" : "false");
        o += ",\"uploads\":" + std::to_string(v.uploads);
        o += ",\"uploads_per_s\":" + num(v.uploadsPerSecond);
        o += ",\"upload_ms\":" + num(v.uploadMs);
        o += ",\"upload_ms_max\":" + num(v.uploadMsMax);
        o += ",\"publish_after_end_ms\":" + num(v.publishAfterEndMs);
        o += ",\"publish_after_arrival_ms\":" + num(v.publishAfterArrivalMs);
        o += ",\"host_after_gpu_us\":" + num(v.hostAfterGpuUs);
        o += ",\"skipped\":" + std::to_string(v.skipped);
        o += ",\"errors\":" + std::to_string(v.errors);
        o += "}";
        return o;
    }

    bool GpuCopy::libraryAvailable(std::string* why)
    {
        if (!api().ok && why != nullptr)
        {
            *why = api().missing;
        }
        return api().ok;
    }

    struct GpuCopy::Impl
    {
        GpuSelector selector;
        std::string domain;
        std::string flow;
        std::uint64_t grainSize = 0;
        mxlRational rate{};
        std::string label;
        std::shared_ptr<GpuCopyStatus> status;
        GpuCopyMetrics metrics;

        // The grain path's state: the capture thread(s) hold `mutex` while
        // they use it; the setup thread swaps it under `mutex` (and raises
        // `swapping` first, so a capture thread skips that grain instead of
        // waiting for it).
        std::mutex mutex;
        mxlGpuWriter writer = nullptr;
        mxlGpuCudaMemory memory = nullptr;
        std::uint64_t base = 0;
        std::uint32_t slots = 0;
        mxlGpuCudaUploader uploader = nullptr;
        std::set<std::uint8_t const*> registered; // host grains page-locked (or tried)
        std::uint64_t lastIndex = UINT64_MAX;
        std::uint64_t lastGpuCommitNs = 0;
        double uploadMs = 0;
        double publishAfterEndMs = 0;
        double publishAfterArrivalMs = 0;
        double hostAfterGpuUs = 0;

        std::atomic<bool> ready{false};
        std::atomic<bool> readers{false};
        std::atomic<bool> swapping{false};
        std::atomic<bool> failed{false};
        std::atomic<std::uint64_t> uploads{0};
        std::atomic<std::uint64_t> skipped{0};
        std::atomic<std::uint64_t> errors{0};
        std::atomic<std::uint64_t> windowMaxNs{0};
        std::string failReason; // under mutex

        int ordinal = -1;
        std::array<std::uint8_t, 16> uuid{};

        std::mutex stopMutex;
        std::condition_variable stopCv;
        std::atomic<bool> stop{false};
        std::thread thread;

        void setState(std::string const& state, std::string const& reason)
        {
            status->update([&](GpuCopyView& v) {
                v.state = state;
                v.reason = reason;
            });
        }

        bool sleepFor(std::chrono::steady_clock::duration d)
        {
            std::unique_lock lock{stopMutex};
            return !stopCv.wait_for(lock, d, [this] {
                return stop.load();
            });
        }

        // ---- grain path (capture thread) ------------------------------------

        void fail(std::string const& what, mxlGpuStatus s, std::uint64_t index)
        {
            // Held: mutex. Logged once; the setup thread lets the copy go.
            errors.fetch_add(1);
            if (metrics.errors != nullptr)
            {
                metrics.errors->inc();
            }
            if (!failed.exchange(true))
            {
                failReason = what + "_" + name(s);
                log::error("gpu_copy_failed",
                    {{"channel", label}, {"flow_id", flow}, {"what", what}, {"status", name(s)}, {"grain_index", index},
                        {"details", "the GPU copy of this flow is off until the flow is opened again; host grains are unaffected"}});
                std::lock_guard const lock{stopMutex};
                stopCv.notify_all();
            }
        }

        void beforeHostCommit(std::uint64_t index, std::uint8_t const* payload, std::uint64_t size, std::uint64_t arrivalNs)
        {
            if (!ready.load(std::memory_order_acquire) || failed.load(std::memory_order_relaxed) || swapping.load(std::memory_order_acquire))
            {
                return;
            }
            std::lock_guard const lock{mutex};
            if (writer == nullptr || failed.load(std::memory_order_relaxed))
            {
                return;
            }
            api().heartbeat(writer);
            if (!readers.load(std::memory_order_relaxed))
            {
                skipped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            auto const t0 = ::mxlGetTime();
            std::uint64_t offset = 0;
            if (auto const s = api().beginGrain(writer, index, &offset); s != MXL_GPU_OK)
            {
                fail("begin", s, index);
                return;
            }
            // Page-lock each host grain once (the library caches it too); one
            // that can't be is still copied, pageable.
            if (registered.insert(payload).second)
            {
                api().registerHost(uploader, payload, size);
            }
            if (auto const s = api().upload(uploader, base + offset, payload, std::min(size, grainSize)); s != MXL_GPU_OK)
            {
                fail("upload", s, index);
                return;
            }
            // Published before the host grain is committed: in step (protocol §4).
            if (auto const s = api().commitGrain(writer, index); s != MXL_GPU_OK)
            {
                fail("commit", s, index);
                return;
            }
            auto const t1 = ::mxlGetTime();
            lastIndex = index;
            lastGpuCommitNs = t1;
            auto const ns = t1 - t0;
            uploadMs = smooth(uploadMs, static_cast<double>(ns) / 1e6);
            auto const end = ::mxlIndexToTimestamp(&rate, index + 1);
            publishAfterEndMs = smooth(publishAfterEndMs, (static_cast<double>(t1) - static_cast<double>(end)) / 1e6);
            if (arrivalNs != 0)
            {
                publishAfterArrivalMs = smooth(publishAfterArrivalMs, (static_cast<double>(t1) - static_cast<double>(arrivalNs)) / 1e6);
            }
            std::uint64_t seen = windowMaxNs.load(std::memory_order_relaxed);
            while (ns > seen && !windowMaxNs.compare_exchange_weak(seen, ns, std::memory_order_relaxed))
            {
            }
            uploads.fetch_add(1, std::memory_order_relaxed);
            if (metrics.uploads != nullptr)
            {
                metrics.uploads->inc();
            }
            if (metrics.uploadSeconds != nullptr)
            {
                metrics.uploadSeconds->observe(static_cast<double>(ns) / 1e9);
            }
        }

        void afterHostCommit(std::uint64_t index)
        {
            if (!ready.load(std::memory_order_acquire) || swapping.load(std::memory_order_acquire))
            {
                return;
            }
            std::lock_guard const lock{mutex};
            if (index == lastIndex && lastGpuCommitNs != 0)
            {
                hostAfterGpuUs = smooth(hostAfterGpuUs, static_cast<double>(::mxlGetTime() - lastGpuCommitNs) / 1e3);
            }
        }

        void heartbeatOnly()
        {
            if (!ready.load(std::memory_order_acquire) || failed.load(std::memory_order_relaxed) || swapping.load(std::memory_order_acquire))
            {
                return;
            }
            std::lock_guard const lock{mutex};
            if (writer != nullptr)
            {
                api().heartbeat(writer);
            }
        }

        // ---- setup thread -----------------------------------------------------

        // A ring of max(16, what readers ask for) slots, and its filler.
        mxlGpuStatus become(std::uint32_t wanted, mxlGpuWriter& newWriter, mxlGpuCudaMemory& newMemory, std::uint64_t& newBase,
            std::uint32_t& newSlots)
        {
            newSlots = std::min(kMaxSlots, std::max(kSlots, wanted));
            mxlGpuWriterConfig config{};
            auto s = api().cudaAllocate(ordinal, grainSize, newSlots, &config, &newBase, &newMemory);
            if (s != MXL_GPU_OK)
            {
                newMemory = nullptr;
                return s;
            }
            config.flags = MXL_GPU_WRITER_NATIVE;
            s = api().createWriter(domain.c_str(), flow.c_str(), &config, kLockTimeoutNs, &newWriter);
            ::close(config.fd);
            if (s != MXL_GPU_OK)
            {
                newWriter = nullptr;
                api().cudaFree(newMemory);
                newMemory = nullptr;
            }
            return s;
        }

        void publishStatus(double seconds, std::uint64_t& lastUploads)
        {
            auto const n = uploads.load();
            double up = 0;
            double hostAfter = 0;
            double afterEnd = 0;
            double afterArrival = 0;
            std::uint32_t sl = 0;
            std::uint64_t gen = 0;
            {
                std::lock_guard const lock{mutex};
                up = uploadMs;
                hostAfter = hostAfterGpuUs;
                afterEnd = publishAfterEndMs;
                afterArrival = publishAfterArrivalMs;
                sl = slots;
                gen = writer != nullptr ? api().generation(writer) : 0;
            }
            auto const maxNs = windowMaxNs.exchange(0);
            bool const r = readers.load();
            status->update([&](GpuCopyView& v) {
                v.readers = r;
                v.slots = sl;
                v.generation = gen;
                v.uploads = n;
                v.skipped = skipped.load();
                v.errors = errors.load();
                v.uploadsPerSecond = seconds > 0 ? static_cast<double>(n - lastUploads) / seconds : 0;
                v.uploadMs = up;
                v.uploadMsMax = static_cast<double>(maxNs) / 1e6;
                v.publishAfterEndMs = afterEnd;
                v.publishAfterArrivalMs = afterArrival;
                v.hostAfterGpuUs = hostAfter;
            });
            lastUploads = n;
        }

        void release()
        {
            ready.store(false, std::memory_order_release);
            std::lock_guard const lock{mutex};
            if (writer != nullptr)
            {
                api().releaseWriter(writer);
                writer = nullptr;
            }
            if (memory != nullptr)
            {
                api().cudaFree(memory);
                memory = nullptr;
                base = 0;
            }
            // Unregisters the host grains: before the flow writer unmaps them.
            if (uploader != nullptr)
            {
                api().releaseUploader(uploader);
                uploader = nullptr;
            }
            registered.clear();
            if (metrics.uploading != nullptr)
            {
                metrics.uploading->set(0);
            }
        }

        void unavailable(std::string const& reason)
        {
            setState("unavailable", reason);
            // auto: a host without a GPU is normal; a GPU named explicitly is expected.
            if (selector.kind == GpuSelector::Kind::Auto)
            {
                log::info("gpu_copy_unavailable", {{"channel", label}, {"flow_id", flow}, {"reason", reason}});
            }
            else
            {
                log::warn("gpu_copy_unavailable", {{"channel", label}, {"flow_id", flow}, {"reason", reason}});
            }
        }

        bool resolveGpu()
        {
            std::string why;
            if (!libraryAvailable(&why))
            {
                unavailable(why);
                return false;
            }
            if (grainSize == 0)
            {
                unavailable("no_grain_size");
                return false;
            }
            switch (selector.kind)
            {
                case GpuSelector::Kind::Off: return false;
                case GpuSelector::Kind::Auto:
                case GpuSelector::Kind::Ordinal:
                {
                    ordinal = selector.kind == GpuSelector::Kind::Auto ? 0 : selector.ordinal;
                    if (auto const s = api().cudaUuid(ordinal, uuid.data()); s != MXL_GPU_OK)
                    {
                        unavailable(s == MXL_GPU_ERR_NO_CUDA ? "no_cuda" : std::string("gpu_") + std::to_string(ordinal) + "_" + name(s));
                        return false;
                    }
                    break;
                }
                case GpuSelector::Kind::Uuid:
                {
                    uuid = selector.uuid;
                    if (auto const s = api().cudaOrdinal(uuid.data(), &ordinal); s != MXL_GPU_OK)
                    {
                        unavailable(s == MXL_GPU_ERR_NO_CUDA ? "no_cuda" : std::string("gpu_not_found_") + name(s));
                        return false;
                    }
                    break;
                }
            }
            mxlGpuCudaUploader up = nullptr;
            if (auto const s = api().createUploader(ordinal, &up); s != MXL_GPU_OK)
            {
                unavailable(std::string("uploader_") + name(s));
                return false;
            }
            {
                std::lock_guard const lock{mutex};
                uploader = up;
            }
            status->update([&](GpuCopyView& v) {
                v.gpu = ordinal;
                v.gpuUuid = gpuUuidString(uuid);
            });
            return true;
        }

        void run()
        {
            util::setThreadName("gpu-copy");
            setState("starting", "");
            if (!resolveGpu())
            {
                return;
            }
            using Clock = std::chrono::steady_clock;
            bool loggedBusy = false;
            bool lastReaders = false;
            auto nextWanted = Clock::now();
            auto lastStatus = Clock::now();
            std::uint64_t lastUploads = 0;
            while (!stop.load())
            {
                if (failed.load())
                {
                    std::string reason;
                    {
                        std::lock_guard const lock{mutex};
                        reason = failReason;
                    }
                    release();
                    setState("error", reason);
                    publishStatus(0, lastUploads);
                    return;
                }
                if (!ready.load())
                {
                    std::uint32_t wanted = 0;
                    api().wantedSlots(domain.c_str(), flow.c_str(), uuid.data(), &wanted);
                    mxlGpuWriter w = nullptr;
                    mxlGpuCudaMemory m = nullptr;
                    std::uint64_t b = 0;
                    std::uint32_t n = 0;
                    auto const s = become(wanted, w, m, b, n);
                    if (s == MXL_GPU_ERR_LOCKED || s == MXL_GPU_ERR_TIMEOUT)
                    {
                        // An agent (or a stale native writer) fills the copy.
                        setState("waiting", "filler_busy");
                        if (!loggedBusy)
                        {
                            log::warn("gpu_copy_waiting", {{"channel", label}, {"flow_id", flow}, {"details", "another process fills the GPU copy; retrying"}});
                            loggedBusy = true;
                        }
                        if (!sleepFor(kRetry))
                        {
                            break;
                        }
                        continue;
                    }
                    if (s != MXL_GPU_OK)
                    {
                        errors.fetch_add(1);
                        if (metrics.errors != nullptr)
                        {
                            metrics.errors->inc();
                        }
                        log::error("gpu_copy_failed", {{"channel", label}, {"flow_id", flow}, {"what", "open"}, {"status", name(s)}});
                        release();
                        setState("error", std::string("open_") + name(s));
                        return;
                    }
                    {
                        std::lock_guard const lock{mutex};
                        writer = w;
                        memory = m;
                        base = b;
                        slots = n;
                    }
                    readers.store(false);
                    lastReaders = false;
                    ready.store(true, std::memory_order_release);
                    setState("idle", "no_readers");
                    publishStatus(0, lastUploads);
                    log::info("gpu_copy_open",
                        {{"channel", label}, {"flow_id", flow}, {"gpu", ordinal}, {"gpu_uuid", gpuUuidString(uuid)}, {"slots", n},
                            {"generation", api().generation(w)}, {"grain_size", grainSize}});
                    nextWanted = Clock::now() + kWantedEvery;
                }

                // Readers: upload only while someone reads the copy.
                bool r = false;
                api().hasReaders(writer, &r);
                readers.store(r, std::memory_order_relaxed);
                if (r != lastReaders)
                {
                    lastReaders = r;
                    setState(r ? "active" : "idle", r ? "" : "no_readers");
                    if (metrics.uploading != nullptr)
                    {
                        metrics.uploading->set(r ? 1 : 0);
                    }
                    log::info("gpu_copy_readers", {{"channel", label}, {"flow_id", flow}, {"readers", r}});
                }

                // A reader asked for a deeper ring: a bigger one, a new generation.
                if (auto const now = Clock::now(); now >= nextWanted)
                {
                    nextWanted = now + kWantedEvery;
                    std::uint32_t wanted = 0;
                    if (api().writerWantedSlots(writer, &wanted) == MXL_GPU_OK && wanted > slots && slots < kMaxSlots)
                    {
                        grow(wanted);
                    }
                }

                if (auto const now = Clock::now(); now - lastStatus >= kStatusEvery)
                {
                    publishStatus(std::chrono::duration<double>(now - lastStatus).count(), lastUploads);
                    lastStatus = now;
                }
                if (!sleepFor(kTick))
                {
                    break;
                }
            }
            release();
            setState("off", "stopped");
        }

        void grow(std::uint32_t wanted)
        {
            auto const was = slots;
            std::uint32_t const count = std::min(kMaxSlots, std::max(kSlots, wanted));
            mxlGpuWriterConfig config{};
            mxlGpuCudaMemory m = nullptr;
            std::uint64_t b = 0;
            if (auto const s = api().cudaAllocate(ordinal, grainSize, count, &config, &b, &m); s != MXL_GPU_OK)
            {
                log::warn("gpu_copy_grow_failed", {{"channel", label}, {"flow_id", flow}, {"slots", count}, {"status", name(s)}});
                return;
            }
            config.flags = MXL_GPU_WRITER_NATIVE;
            mxlGpuCudaMemory old = nullptr;
            mxlGpuWriter oldWriter = nullptr;
            // Capture threads skip grains from here on; the lock only waits
            // for one still uploading. The slow part runs without it.
            swapping.store(true, std::memory_order_release);
            {
                std::lock_guard const lock{mutex};
                oldWriter = writer;
                writer = nullptr;
            }
            api().releaseWriter(oldWriter);
            // We held `native` until now: an agent is not filling this copy.
            mxlGpuWriter w = nullptr;
            mxlGpuStatus const s = api().createWriter(domain.c_str(), flow.c_str(), &config, kLockTimeoutNs, &w);
            {
                std::lock_guard const lock{mutex};
                if (s == MXL_GPU_OK)
                {
                    writer = w;
                    old = memory;
                    memory = m;
                    base = b;
                    slots = count;
                }
                else
                {
                    old = m;
                    failed.store(true);
                    failReason = std::string("grow_") + name(s);
                }
            }
            swapping.store(false, std::memory_order_release);
            ::close(config.fd);
            api().cudaFree(old);
            if (s != MXL_GPU_OK)
            {
                errors.fetch_add(1);
                log::error("gpu_copy_failed", {{"channel", label}, {"flow_id", flow}, {"what", "grow"}, {"status", name(s)}});
                return;
            }
            log::info("gpu_copy_grown", {{"channel", label}, {"flow_id", flow}, {"slots", count}, {"was", was}, {"generation", api().generation(writer)}});
        }
    };

    GpuCopy::GpuCopy(GpuSelector selector, std::string domainPath, std::string flowId, std::uint64_t grainSize, mxlRational grainRate,
        std::string label, std::shared_ptr<GpuCopyStatus> status, GpuCopyMetrics metrics)
        : _impl(std::make_unique<Impl>())
    {
        auto& i = *_impl;
        i.selector = selector;
        i.domain = std::move(domainPath);
        i.flow = std::move(flowId);
        i.grainSize = grainSize;
        i.rate = grainRate;
        i.label = std::move(label);
        i.status = status ? std::move(status) : std::make_shared<GpuCopyStatus>();
        i.metrics = metrics;
        i.status->update([&](GpuCopyView& v) {
            v = GpuCopyView{};
            v.state = selector.enabled() ? "starting" : "off";
        });
        if (selector.enabled())
        {
            i.thread = std::thread([&i] {
                i.run();
            });
        }
    }

    GpuCopy::~GpuCopy()
    {
        {
            std::lock_guard const lock{_impl->stopMutex};
            _impl->stop = true;
        }
        _impl->stopCv.notify_all();
        if (_impl->thread.joinable())
        {
            _impl->thread.join();
        }
        _impl->release();
    }

    void GpuCopy::beforeHostCommit(std::uint64_t index, std::uint8_t const* payload, std::uint64_t size, std::uint64_t arrivalNs)
    {
        _impl->beforeHostCommit(index, payload, size, arrivalNs);
    }

    void GpuCopy::afterHostCommit(std::uint64_t index)
    {
        _impl->afterHostCommit(index);
    }

    void GpuCopy::heartbeatOnly()
    {
        _impl->heartbeatOnly();
    }
}
