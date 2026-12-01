# -*- coding: utf-8 -*-
# proto 读回：READBACK buffer + 规范 tex->buf footprint（三处编辑）
import io

p = 'tools/proto/proto_main.cpp'
s = io.open(p, encoding='utf-8').read()

NL = chr(10)  # 换行仅用于打印串拼装；C 源里的 "\n" 用反斜杠显式构造

old = """    // Output readback probe: full-size READBACK texture + CopyResource (classic)
    ID3D12Resource* outRead = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&outRead))))
            die("outRead", E_FAIL);
    }"""
new = """    // Output readback probe: READBACK buffer + tex->buf CopyTextureRegion
    // (footprint: format == src format, RowPitch 256-aligned, offset 0)
    ID3D12Resource* outRead = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = SIZE_T(w) * 4 * h;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&outRead))))
            die("outRead", E_FAIL);
    }"""
assert s.count(old) == 1, 'readback creation'
s = s.replace(old, new)

old2 = """        list->CopyResource(outRead, outTex);
        list->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, tsReadback, 0);"""
new2 = """        {
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = outRead;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Offset = 0;
            dst.PlacedFootprint.Footprint.Width = w;
            dst.PlacedFootprint.Footprint.Height = h;
            dst.PlacedFootprint.Footprint.Depth = 1;
            dst.PlacedFootprint.Footprint.RowPitch = w * 4;
            dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = outTex;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = 0;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        list->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, tsReadback, 0);"""
assert s.count(old2) == 1, 'copy block'
s = s.replace(old2, new2)

old3 = """                    const auto* px = static_cast<const uint8_t*>(om);
                    std::printf("outProbe: tick=%d (0,0)=(%u,%u,%u,%u) (16,16)=(%u,%u,%u,%u) (31,31)=(%u,%u,%u,%u)" + NL_PLACEHOLDER + '"""'.replace('"""','') + '"""' if False else '',
                    t, px[0], px[1], px[2], px[3],"""
# 上面这行写法太绕——直接定位真实行文本
real = '''                    std::printf("outProbe: tick=%d (0,0)=(%u,%u,%u,%u) (16,16)=(%u,%u,%u,%u) (31,31)=(%u,%u,%u,%u)\\n",'''
real_file = real.replace('\\\\n', chr(92) + 'n')
assert s.count(real_file) == 1, 'printf anchor'
new3_file = '''                    auto at = [&](unsigned x, unsigned y) { return px + y * (w * 4) + x * 4; };
                    std::printf("outProbe: tick=%d (0,0)=(%u,%u,%u,%u) (16,16)=(%u,%u,%u,%u) (31,31)=(%u,%u,%u,%u)''' + chr(92) + 'n",'
s = s.replace(real_file, new3_file)

old4 = """                                t, px[0], px[1], px[2], px[3],
                                px[(16 * 32 + 16) * 4], px[(16 * 32 + 16) * 4 + 1],
                                px[(16 * 32 + 16) * 4 + 2], px[(16 * 32 + 16) * 4 + 3],
                                px[(31 * 32 + 31) * 4], px[(31 * 32 + 31) * 4 + 1],
                                px[(31 * 32 + 31) * 4 + 2], px[(31 * 32 + 31) * 4 + 3]);"""
new4 = """                                t, at(0, 0)[0], at(0, 0)[1], at(0, 0)[2], at(0, 0)[3],
                                at(16, 16)[0], at(16, 16)[1], at(16, 16)[2], at(16, 16)[3],
                                at(31, 31)[0], at(31, 31)[1], at(31, 31)[2], at(31, 31)[3]);"""
assert s.count(old4) == 1, 'indices anchor'
s = s.replace(old4, new4)

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('readback buffer patch applied')
