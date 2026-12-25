#pragma once

#include "runtime/gs/gs_backend.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

struct GSRegisters;
class GSRaster;
class GSHiRes;

// Draws on the CPU. With SetAsync the caller only records commands; a GS thread executes them in order and
// spreads the drawing over raster threads. Whatever reads local memory or transfer state first waits for
// the recorded commands. Presentation shows the frame captured at the latest vblank the GS thread reached.
class GSCpuBackend final : public GSRasterBackend
{
public:
    GSCpuBackend();
    ~GSCpuBackend() override;

    // Threads that rasterize, the GS thread included; 0 picks the default (PS2X_GS_THREADS, else most cores).
    void SetRasterThreads(uint32_t participants);
    void SetAsync(bool enabled);
    // The guest's privileged GS registers, captured with local memory at each vblank in the stream.
    void SetDisplayRegisters(const GSRegisters *regs);
    // A vertical blank has passed. Without this call the backend only notices it at the next command, and a
    // game that finished drawing early sends none until the blank after that.
    void VerticalBlank() { CheckVblank(); }
    // For the window's thread: waits, at most `timeout`, for a picture newer than number `seen` and returns
    // the number of the newest one.
    uint64_t WaitForCapture(uint64_t seen, std::chrono::milliseconds timeout);
    // Has everything drawn in high resolution as well, from the next vblank on; null ends that and, since
    // the object may go away afterwards, waits for it.
    void SetHiRes(GSHiRes *hires);
    // Whether picture `number` exists in high resolution.
    bool CapturedInHiRes(uint64_t number);
    GSRaster *Raster() { return m_raster.get(); } // tests

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void SetDrawState(const GSDrawState &state) override;
    void DrawVertices(const GSVertex *vertices, uint32_t count) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

private:
    enum class Kind : uint32_t
    {
        State,
        Primitives,
        Clut,
        Transfer,
        Image,
        TextureFlush,
        Clear,
        WriteVram,
        Capture,
    };
    struct alignas(32) Header
    {
        Kind kind;
        uint32_t bytes;    // payload, without padding
        uint32_t vertices; // per primitive
    };
    struct Chunk
    {
        std::unique_ptr<uint8_t[]> storage;
        uint8_t *data = nullptr;
        size_t capacity = 0, used = 0;
        uint32_t captures = 0;
    };

    uint8_t *Append(Kind kind, size_t bytes);
    void CheckVblank();
    void Publish();
    void WaitForQueue() const;
    void RunQueue();
    void Execute(const Chunk &chunk);
    void ReportStats();

    void BeginTransferNow(const GSTransferCommand &command);
    void UploadImageNow(const uint8_t *data, uint32_t sizeBytes);
    void LocalToLocal();
    void LocalToHost();
    void ClearFramebufferNow(const GSContext &context, uint32_t rgba);
    void WriteVramNow(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);
    void CaptureFrameNow(const GSPresentationRequest &display);

    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0;
    uint32_t m_threads = 0;
    std::unique_ptr<GSRaster> m_raster;
    std::atomic<GSHiRes *> m_hires{nullptr};
    std::atomic<bool> m_keepSmall{false}; // primitives that reach no pixel of the console may still show

    // Recording side.
    std::unique_ptr<Chunk> m_chunk;
    Header *m_open = nullptr; // a Primitives command that can still grow
    GSDrawState m_state{}; // as last recorded
    bool m_hasState = false;
    int m_offset[2]{};
    int m_scissor[4]{};
    uint32_t m_primitiveType = 0;
    const GSRegisters *m_displayRegs = nullptr;
    uint64_t m_lastVblank = 0;

    // Shared.
    bool m_async = false;
    std::thread m_thread;
    mutable std::mutex m_queueMutex;
    mutable std::condition_variable m_queueReady, m_queueProgress;
    std::deque<std::unique_ptr<Chunk>> m_queue;
    std::vector<std::unique_ptr<Chunk>> m_free;
    uint64_t m_submitted = 0, m_completed = 0;
    uint32_t m_capturesQueued = 0;
    bool m_stop = false;

    // Executing side.
    GSTransferCommand m_transfer{};
    GSTransferSnapshot m_transferState{};
    std::vector<uint8_t> m_localToHost;
    size_t m_localToHostRead = 0;
    // A CT24/CT16 pixel can straddle two IMAGE packets; its first bytes wait here.
    uint8_t m_carry[4]{};
    uint32_t m_carryBytes = 0;

    std::mutex m_captureMutex;
    std::condition_variable m_captureReady;
    uint64_t m_captureNumber = 0, m_nativeNumber = 0; // the newest, and the newest without a high-resolution twin
    std::shared_ptr<std::vector<uint8_t>> m_captured, m_captureSpare;
    GSPresentationRequest m_capturedDisplay{};
};
