# -*- coding: utf-8 -*-
# proto 读回改经典纹理方式（仅前两处编辑）
import io

p = 'tools/proto/proto_main.cpp'
s = io.open(p, encoding='utf-8').read()

old = """    // Output readback probe (diagnose whether the dispatch really writes)
    ID3D12Resource* outRead = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = 256 * 32; /* RowPitch must be 256-aligned */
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
new = """    // Output readback probe: full-size READBACK texture + CopyResource (classic)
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
assert s.count(old) == 1, 'readback tex'
s = s.replace(old, new)

old = """        if (false) { // BISECT: 屏蔽拷贝块
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = outRead;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Footprint.Width = 32;
            dst.PlacedFootprint.Footprint.Height = 32;
            dst.PlacedFootprint.Footprint.Depth = 1;
            dst.PlacedFootprint.Footprint.RowPitch = 256;
            dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // 须等于源纹理格式
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = outTex;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = 0;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        list->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, tsReadback, 0);"""
new = """        list->CopyResource(outRead, outTex);
        list->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, tsReadback, 0);"""
assert s.count(old) == 1, 'copy resource'
s = s.replace(old, new)

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('edits 1-2 applied')
