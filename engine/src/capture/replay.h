// 帧回放源（M3.5）：读 XSR2 录制文件，按录制节奏喂帧环——离线驱动管线验证。
//
// 模式：
//   带目标窗（--hwnd）：完整活管线（采集槽环 → 判据/光流 → 合成 → 呈现）
//   无目标窗（headless）：采集槽环 → 判据/光流 → 计数与判定序列输出后退出
// 每帧：CreateTexture2D(initialData) 临时纹理 → ring.submitFrame → 释放
//（短验证可接受；复用池是 M4 优化项）。帧间隔按录制 QPC 差真实节奏回放。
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
#include <string>
#include <thread>
#include <vector>

#include "../common/log.h"
#include "../common/qpc.h"
#include "shared_ring.h"

namespace xs::capture {

class ReplaySource {
public:
    ~ReplaySource() { stop(); }

    bool open(const std::string& path, uint32_t& w, uint32_t& h, uint64_t& frames,
              std::string& reason)
    {
        file_ = std::fopen(path.c_str(), "rb");
        if (!file_) {
            reason = "cannot open replay file";
            return false;
        }
        uint8_t head[28] = {};
        if (std::fread(head, 1, sizeof(head), file_) != sizeof(head)
            || std::memcmp(head, "XSR2", 4) != 0) {
            reason = "bad replay header";
            return false;
        }
        uint32_t ver = 0, fmt = 0;
        std::memcpy(&ver, head + 4, 4);
        std::memcpy(&w, head + 8, 4);
        std::memcpy(&h, head + 12, 4);
        std::memcpy(&fmt, head + 16, 4);
        std::memcpy(&frames_, head + 20, 8);
        if (ver != 1 || fmt != 0 || frames_ == 0) {
            reason = "unsupported replay version/format";
            return false;
        }
        frames = frames_;
        return true;
    }

    // 回放线程：按录制节奏喂帧环。返回喂入帧数。
    uint64_t start(ID3D11Device* device, SharedRing& ring, std::atomic<bool>* stopFlag)
    {
        device_ = device;
        ring_ = &ring;
        stopFlag_ = stopFlag;
        thread_ = std::thread([this] { run(); });
        return frames_;
    }

    void stop()
    {
        if (thread_.joinable()) thread_.join();
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
        }
    }

private:
    void run()
    {
        uint64_t fed = 0;
        uint64_t prevQpc = 0;
        while (!stopFlag_->load(std::memory_order_relaxed) && fed < frames_) {
            uint64_t qpc = 0;
            uint32_t bytes = 0;
            if (std::fread(&qpc, 1, 8, file_) != 8
                || std::fread(&bytes, 1, 4, file_) != 4) break;
            const uint32_t expect =
                ring_->specSnapshot()->width * ring_->specSnapshot()->height * 4;
            if (bytes != expect) {
                logLine("replay: frame size mismatch (%u != %u)", bytes, expect);
                break; // 文件损坏/截断（审阅 P1-3：不校验 = 堆越界读）
            }
            std::vector<uint8_t> data(bytes);
            if (std::fread(data.data(), 1, bytes, file_) != bytes) break;
            // 真实节奏（首帧不等待）
            if (prevQpc && qpc > prevQpc) {
                const double ms = Qpc::deltaMs(int64_t(prevQpc), int64_t(qpc));
                if (ms > 0 && ms < 500) Sleep(DWORD(ms));
            }
            prevQpc = qpc;
            // 上传：BGRA8 临时纹理（initialData）→ 槽环
            D3D11_TEXTURE2D_DESC d{};
            d.Width = ring_->specSnapshot()->width;
            d.Height = ring_->specSnapshot()->height;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{data.data(), d.Width * 4, 0};
            ID3D11Texture2D* tex = nullptr;
            if (FAILED(device_->CreateTexture2D(&d, &init, &tex))) break;
            ring_->submitFrame(tex); // 尺寸不匹配返回 false（丢弃计数由调用侧看）
            tex->Release();
            ++fed;
        }
        fedFrames_.store(fed, std::memory_order_relaxed);
        logLine("replay: fed %llu/%llu frames", (unsigned long long)fed,
                (unsigned long long)frames_);
    }

    std::FILE* file_ = nullptr;
    uint64_t frames_ = 0;
    ID3D11Device* device_ = nullptr;
    SharedRing* ring_ = nullptr;
    std::atomic<bool>* stopFlag_ = nullptr;
    std::thread thread_;
    std::atomic<uint64_t> fedFrames_{0};
};

} // namespace xs::capture
