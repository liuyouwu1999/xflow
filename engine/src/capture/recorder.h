// 帧录制（M3.5，附录 D XSR2）：采集线程收到的帧（去重前）异步回读写盘。
//
// 格式：头 = 'XSR2' + u32 版本 + u32 宽 + u32 高 + u32 格式(0=BGRA8) + u64 帧数；
//       每帧 = u64 QPC + u32 字节数 + BGRA 原始数据（可选压缩暂不做）。
// 回读：staging 环 ×3 轮转，Map 全程 DO_NOT_WAIT（绝不阻塞采集线程）；
// 写盘：独立写线程 + 有界队列（满则丢新帧并计数——录制不得反压活循环）。
// 停止：flush 队列 → seek 回写头帧数。
#pragma once

// MSVC 的 fopen 弃用告警（C4996 → -Werror）：录制/回放的文件 IO 刻意用可移植
// stdio（fopen_s 是 MSVC 扩展，zig/mingw 侧不保证有）。
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/com.h"
#include "../common/log.h"

namespace xs::capture {

class Recorder {
public:
    static constexpr uint32_t kMagic = 0x32525358; // 'XSR2' little-endian
    static constexpr uint32_t kVersion = 1;
    static constexpr uint32_t kFmtBgra8 = 0;

    ~Recorder() { stop(); }

    bool init(ID3D11Device* device, const std::string& path, uint32_t w, uint32_t h,
              uint64_t maxFrames, std::string& reason)
    {
        device_ = device;
        path_ = path;
        w_ = w;
        h_ = h;
        frameBytes_ = size_t(w) * h * 4;
        maxFrames_ = maxFrames;
        file_ = std::fopen(path.c_str(), "wb");
        if (!file_) {
            reason = "cannot open record file";
            return false;
        }
        uint8_t head[28] = {};
        std::memcpy(head, &kMagic, 4);
        std::memcpy(head + 4, &kVersion, 4);
        std::memcpy(head + 8, &w, 4);
        std::memcpy(head + 12, &h, 4);
        const uint32_t fmt = kFmtBgra8;
        std::memcpy(head + 16, &fmt, 4);
        std::memcpy(head + 20, &maxFrames, 8); // 先写容量，stop 时回写实际帧数
        if (std::fwrite(head, 1, sizeof(head), file_) != sizeof(head)) {
            reason = "record header write failed";
            return false;
        }
        // staging 回读环 ×3
        for (int i = 0; i < 3; ++i) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = w;
            sd.Height = h;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device_->CreateTexture2D(&sd, nullptr, &staging_[i]))) {
                reason = "record staging create failed";
                return false;
            }
            busy_[i] = false;
        }
        writer_ = std::thread([this] { writerLoop(); });
        return true;
    }

    // 采集线程：提交一帧回读（异步；不等待）。满则丢帧计数。
    void submitAsync(ID3D11Texture2D* src, uint64_t qpc)
    {
        if (!file_ || framesWritten_.load(std::memory_order_relaxed) >= maxFrames_) return;
        for (int i = 0; i < 3; ++i) {
            if (busy_[i]) continue;
            ID3D11DeviceContext* ctx = nullptr;
            device_->GetImmediateContext(&ctx);
            ctx->CopyResource(staging_[i], src);
            ctx->Release();
            busy_[i] = true;
            pendingQpc_[i] = qpc;
            pollAll(); // 顺手收已就绪的（含本帧，通常未就绪）
            return;
        }
        dropped_.fetch_add(1, std::memory_order_relaxed); // 环满：丢采集（不阻塞）
    }

    // 采集线程每拍：非阻塞收割就绪帧 → 写线程队列。队列满丢新帧。
    void pollAll()
    {
        if (!file_) return;
        for (int i = 0; i < 3; ++i) {
            if (!busy_[i]) continue;
            ID3D11DeviceContext* ctx = nullptr;
            device_->GetImmediateContext(&ctx);
            D3D11_MAPPED_SUBRESOURCE m{};
            const HRESULT hr = ctx->Map(staging_[i], 0, D3D11_MAP_READ,
                                        0x100000 /*DO_NOT_WAIT*/, &m);
            if (SUCCEEDED(hr)) {
                std::vector<uint8_t> data(frameBytes_);
                const uint8_t* row = static_cast<const uint8_t*>(m.pData);
                for (uint32_t y = 0; y < h_; ++y) {
                    std::memcpy(data.data() + size_t(y) * frameBytes_ / h_, row
                                    + size_t(y) * size_t(m.RowPitch),
                                frameBytes_ / h_);
                }
                ctx->Unmap(staging_[i], 0);
                busy_[i] = false;
                enqueue(pendingQpc_[i], std::move(data));
            }
            ctx->Release();
        }
    }

    uint64_t framesWritten() const { return framesWritten_.load(std::memory_order_relaxed); }
    uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }
    bool full() const { return framesWritten_.load(std::memory_order_relaxed) >= maxFrames_; }
    const std::string& path() const { return path_; }

    void stop()
    {
        if (!file_) return;
        pollAll();
        stop_.store(true, std::memory_order_relaxed);
        if (writer_.joinable()) writer_.join();
        // 回写实际帧数
        std::fseek(file_, long(20), SEEK_SET);
        const uint64_t n = framesWritten_.load(std::memory_order_relaxed);
        std::fwrite(&n, 1, 8, file_);
        std::fclose(file_);
        file_ = nullptr;
        for (int i = 0; i < 3; ++i) safeRelease(staging_[i]);
        logLine("record: %llu frames (%llu dropped)", (unsigned long long)n,
                (unsigned long long)dropped_.load());
    }

private:
    struct Frame {
        uint64_t qpc;
        std::vector<uint8_t> data;
    };

    void enqueue(uint64_t qpc, std::vector<uint8_t>&& data)
    {
        {
            std::lock_guard<std::mutex> lock(m_);
            if (queue_.size() >= kQueueCap) {
                ++dropped_;
                return; // 队列满：丢新帧（不反压活循环）
            }
            queue_.push_back({qpc, std::move(data)});
        }
        cv_.notify_one();
    }

    void writerLoop()
    {
        for (;;) {
            Frame f;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [this] { return stop_.load() || !queue_.empty(); });
                if (queue_.empty() && stop_.load()) break;
                f = std::move(queue_.front());
                queue_.pop_front();
            }
            uint32_t bytes = uint32_t(f.data.size());
            const bool ok = std::fwrite(&f.qpc, 1, 8, file_) == 8
                         && std::fwrite(&bytes, 1, 4, file_) == 4
                         && std::fwrite(f.data.data(), 1, f.data.size(), file_)
                                == f.data.size();
            if (!ok) {
                shortWrites_.fetch_add(1, std::memory_order_relaxed);
                break; // 磁盘满/IO 错误：停止虚增帧数（审阅 P2-4）
            }
            framesWritten_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    static constexpr size_t kQueueCap = 64;
    ID3D11Device* device_ = nullptr;
    std::string path_;
    uint32_t w_ = 0, h_ = 0;
    size_t frameBytes_ = 0;
    uint64_t maxFrames_ = 0;
    std::FILE* file_ = nullptr;
    ID3D11Texture2D* staging_[3] = {};
    bool busy_[3] = {};
    uint64_t pendingQpc_[3] = {};
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Frame> queue_;
    std::thread writer_;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> framesWritten_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> shortWrites_{0};
};

} // namespace xs::capture
