# -*- coding: utf-8 -*-
# M5 批 2：hw-test 加 5 段（4K 合成基准）+ 6 段（resize 重建路径）
import io

p = 'engine/src/hw_test.h'
s = io.open(p, encoding='utf-8').read()

def rep(old, new, tag):
    global s
    assert s.count(old) == 1, 'anchor: ' + tag
    s = s.replace(old, new)

# 在看门狗段之前插入 5/6 两段
anchor = '    // ---- ④看门狗：卡死隐藏 + 恢复重显 ----'
assert s.count(anchor) == 1
insert = '''    // ---- 5 M5 4K 合成基准（验收线：p99 ≤ 0.7×(16.7−Δ) ≈ 10.6ms @60Hz）----
    {
        constexpr UINT W4K = 3840, H4K = 2160;
        compose::ComposeEngineD3D11 comp4k;
        HANDLE ot4k = nullptr, cf4k = nullptr;
        ID3D11DeviceContext* ctx4k = nullptr;
        device->GetImmediateContext(&ctx4k);
        bool bOk = comp4k.init(device, W4K, H4K, &ot4k, &cf4k);
        ID3D11Texture2D* slot4k[8] = {};
        ID3D11Texture2D* back4[2] = {};
        ID3D11Texture2D* fwd4[2] = {};
        ID3D11Texture2D* cost4[2] = {};
        if (bOk) {
            // 合成引擎的槽/流绑定需要同规格纹理（4K + grid4 四分之一分辨率）
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = W4K;
            sd.Height = H4K;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_DEFAULT;
            sd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            for (int i = 0; i < 2 && bOk; ++i) {
                bOk = SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &slot4k[i]));
            }
            D3D11_TEXTURE2D_DESC fd4{};
            fd4.Width = (W4K + 3) / 4;
            fd4.Height = (H4K + 3) / 4;
            fd4.MipLevels = 1;
            fd4.ArraySize = 1;
            fd4.Format = DXGI_FORMAT_R16G16_SINT;
            fd4.SampleDesc.Count = 1;
            fd4.Usage = D3D11_USAGE_DEFAULT;
            fd4.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_TEXTURE2D_DESC cd4 = fd4;
            cd4.Format = DXGI_FORMAT_R8_UINT;
            for (int i = 0; i < 2 && bOk; ++i) {
                bOk = SUCCEEDED(device->CreateTexture2D(&fd4, nullptr, &back4[i]))
                   && SUCCEEDED(device->CreateTexture2D(&fd4, nullptr, &fwd4[i]))
                   && SUCCEEDED(device->CreateTexture2D(&cd4, nullptr, &cost4[i]));
            }
        }
        if (bOk) {
            ID3D11Texture2D* slotList[8] = {};
            for (int i = 0; i < 8; ++i) slotList[i] = slot4k[i % 2];
            bOk = comp4k.bindSlotTextures(slotList, 8)
               && comp4k.bindFlowTextures(back4[0], fwd4[0], back4[1], fwd4[1]);
            (void)ctx4k;
        }
        double p50 = 0, p99 = 0;
        if (bOk) {
            // 预热 + 200 拍计时间戳
            for (int i = 0; i < 10; ++i) {
                comp4k.submitFrame(0, 1, 0, 0.5f);
                comp4k.pollSynthGpuMs();
                Sleep(8);
            }
            std::vector<double> samples;
            samples.reserve(200);
            for (int i = 0; i < 200; ++i) {
                comp4k.submitFrame(i % 2, (i + 1) % 2, (i / 2) % 2, 0.5f);
                // 等本拍 timestamp 就绪（DONOTWAIT 轮询，不阻塞 CPU 长睡）
                for (int k = 0; k < 200; ++k) {
                    const double v = comp4k.pollSynthGpuMs();
                    static double last = -1;
                    if (v > 0 && v != last) {
                        samples.push_back(v);
                        last = v;
                        break;
                    }
                    Sleep(1);
                }
            }
            if (!samples.empty()) {
                std::sort(samples.begin(), samples.end());
                p50 = samples[samples.size() / 2];
                p99 = samples[std::min(samples.size() - 1, size_t(samples.size() * 0.99))];
            }
        }
        // 验收线：0.7 × (16.67 − 1.5Δ≈1.5) ≈ 10.6ms
        const bool ok4k = p99 > 0.0 && p99 <= 10.6;
        add("compose_4k_budget", ok4k,
            bOk ? ("p50=" + std::to_string(p50) + "ms p99=" + std::to_string(p99)
                   + "ms (budget 10.6ms)")
                : "4k compose init failed");
        comp4k.destroy();
        for (int i = 0; i < 2; ++i) {
            safeRelease(slot4k[i]);
            safeRelease(back4[i]);
            safeRelease(fwd4[i]);
            safeRelease(cost4[i]);
        }
        if (ot4k) CloseHandle(ot4k);
        if (cf4k) CloseHandle(cf4k);
        ctx4k->Release();
    }

    // ---- 6 M5 resize 重建路径（§6.9：窗口尺寸变化 → 环重建 → 呈现恢复）----
    {
        std::shared_ptr<const capture::RingSpec> specA = ring.specSnapshot();
        const uint64_t epochA = specA->epoch;
        RECT rcOld{};
        GetWindowRect(target.hwnd(), &rcOld);
        // 拉大测试窗（WGC 源 → sink rebuild → epoch+1）
        SetWindowPos(target.hwnd(), nullptr, 0, 0, specA->width + 120, specA->height + 90,
                     SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER);
        uint64_t epochB = epochA;
        int64_t fenceAfter = ring.lastSubmitFenceValue();
        const int64_t t0r = Qpc::now();
        while (Qpc::deltaMs(t0r, Qpc::now()) < 4000.0) {
            drainSource();
            if (ring.specSnapshot()->epoch > epochA
                && ring.lastSubmitFenceValue() > fenceAfter + 5) {
                epochB = ring.specSnapshot()->epoch;
                break;
            }
            Sleep(20);
        }
        const bool rebuilt = epochB > epochA;
        std::shared_ptr<const capture::RingSpec> specB = ring.specSnapshot();
        add("resize_rebuild", rebuilt && specB->width == specA->width + 120,
            "epoch " + std::to_string((unsigned long long)epochA) + "->"
                + std::to_string((unsigned long long)epochB) + " size "
                + std::to_string(specB->width) + "x" + std::to_string(specB->height));
        // 恢复原尺寸（后续段依赖 320x240 窗）
        SetWindowPos(target.hwnd(), nullptr, 0, 0, specA->width, specA->height,
                     SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER);
        const int64_t t1r = Qpc::now();
        while (Qpc::deltaMs(t1r, Qpc::now()) < 3000.0) {
            drainSource();
            if (ring.specSnapshot()->epoch > epochB) break;
            Sleep(20);
        }
        add("resize_restore", ring.specSnapshot()->epoch > epochB,
            "epoch restored to " + std::to_string((unsigned long long)ring.specSnapshot()->epoch));
        SetWindowPos(target.hwnd(), nullptr, rcOld.left, rcOld.top, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
    }

''' + anchor
s = s.replace(anchor, insert)

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('hw_test M5 sections added')
