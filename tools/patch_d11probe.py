# -*- coding: utf-8 -*-
# D3D11 探针 v3 三处编辑（幂等）
from pathlib import Path

p = Path(__file__).resolve().parent.parent / 'build' / 'local' / 'nvofd11probe.cpp'
s = p.read_text(encoding='utf-8')

# 1) 输入纹理 bind flags
if 'D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS' not in s:
    old = """    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    ID3D11Texture2D *texA = nullptr, *texB = nullptr;"""
    new = """    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ID3D11Texture2D *texA = nullptr, *texB = nullptr;"""
    assert s.count(old) == 1, 'bind flags'
    s = s.replace(old, new)

# 2) 输出纹理化
if 'fd.Width' not in s:
    old = """    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = W * H * 4;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    ID3D11Buffer *flowOut = nullptr, *flowOutBwd = nullptr;
    dev->CreateBuffer(&bd, nullptr, &flowOut);
    dev->CreateBuffer(&bd, nullptr, &flowOutBwd);
    D3D11_BUFFER_DESC cbd = bd;
    cbd.ByteWidth = W * H;
    ID3D11Buffer *costOut = nullptr, *costBwd = nullptr;
    dev->CreateBuffer(&cbd, nullptr, &costOut);
    dev->CreateBuffer(&cbd, nullptr, &costBwd);"""
    new = """    const UINT FW = (W + 3) / 4, FH = (H + 3) / 4;
    D3D11_TEXTURE2D_DESC fd{};
    fd.Width = FW;
    fd.Height = FH;
    fd.MipLevels = 1;
    fd.ArraySize = 1;
    fd.Format = DXGI_FORMAT_R16G16_SINT;
    fd.SampleDesc.Count = 1;
    fd.Usage = D3D11_USAGE_DEFAULT;
    fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *flowOut = nullptr, *flowOutBwd = nullptr;
    dev->CreateTexture2D(&fd, nullptr, &flowOut);
    dev->CreateTexture2D(&fd, nullptr, &flowOutBwd);
    D3D11_TEXTURE2D_DESC cd{};
    cd = fd;
    cd.Format = DXGI_FORMAT_R8_UINT;
    ID3D11Texture2D *costOut = nullptr, *costBwd = nullptr;
    dev->CreateTexture2D(&cd, nullptr, &costOut);
    dev->CreateTexture2D(&cd, nullptr, &costBwd);"""
    assert s.count(old) == 1, 'outputs'
    s = s.replace(old, new)

# 3) 读回纹理化（幂等：当前还是 buffer 读回）
if 'D3D11_BUFFER_DESC rbd = bd;' in s:
    old = """    ID3D11Buffer* rb = nullptr;
    D3D11_BUFFER_DESC rbd = bd;
    rbd.Usage = D3D11_USAGE_STAGING;
    rbd.BindFlags = 0;
    rbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateBuffer(&rbd, nullptr, &rb);
    ctx->CopyResource(rb, flowOut);
    D3D11_MAPPED_SUBRESOURCE rm{};
    if (SUCCEEDED(ctx->Map(rb, 0, D3D11_MAP_READ, 0, &rm))) {
        const auto* vec = (const int16_t*)rm.pData;
        int nonzero = 0;
        int total = 0;
        for (int px = 16; px < 48; ++px) {
            const int idx = (128 * W + px) * 2;
            const int16_t vx = vec[idx];
            ++total;
            if (vx != 0) ++nonzero;
        }
        printf("moving-region nonzero %d/%d (motion=8px)\\n", nonzero, total);
        ctx->Unmap(rb, 0);
    }"""
    new = """    D3D11_TEXTURE2D_DESC rsd = fd;
    rsd.Usage = D3D11_USAGE_STAGING;
    rsd.BindFlags = 0;
    rsd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* rb = nullptr;
    dev->CreateTexture2D(&rsd, nullptr, &rb);
    ctx->CopyResource(rb, flowOut);
    D3D11_MAPPED_SUBRESOURCE rm{};
    if (SUCCEEDED(ctx->Map(rb, 0, D3D11_MAP_READ, 0, &rm))) {
        const auto* vec = (const int16_t*)rm.pData;
        int nonzero = 0;
        int total = 0;
        int16_t sumX = 0;
        for (UINT gy = 120; gy < 136; ++gy) {
            for (UINT gx = 4; gx < 60; ++gx) {
                const int idx = (gy * FW + gx) * 2;
                const int16_t vx = vec[idx];
                sumX += vx;
                ++total;
                if (vx != 0) ++nonzero;
            }
        }
        printf("flow nonzero %d/%d sumX=%d\\n", nonzero, total, sumX);
        ctx->Unmap(rb, 0);
    }"""
    assert s.count(old) == 1, 'readback'
    s = s.replace(old, new)

with p.open('w', encoding='utf-8', newline='') as f:
    f.write(s)
print('probe v3 edits done')
