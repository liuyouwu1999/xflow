# -*- coding: utf-8 -*-
# 修复批次：present_d3d11 composeTick 移 public + engine_app 五处修正
import io
import re

# 1) present_d3d11.h：把 composeTick 块移到 public 区（setRing 后）
p = 'engine/src/present/present_d3d11.h'
s = io.open(p, encoding='utf-8').read()
m = re.search(r'(    bool composeTick\(HANDLE outTexNt.*?return SUCCEEDED\(hr\);\n    \}\n\n)', s, re.S)
if m:
    block = m.group(1)
    s = s.replace(block, '')
    anchor = '    void setRing(capture::SharedRing* r) { ring_ = r; }'
    assert s.count(anchor) == 1, 'setRing anchor'
    s = s.replace(anchor, anchor + '\n' + block)
    io.open(p, 'w', encoding='utf-8', newline='').write(s)
    print('composeTick -> public')
else:
    print('composeTick already public or not found')

# 2) engine_app.h
p = 'engine/src/engine_app.h'
s = io.open(p, encoding='utf-8').read()

n = 0
if 'of11_.init(device_, ctx0,' in s:
    s = s.replace('of11_.init(device_, ctx0,', 'of11_.init(device11_, ctx0,')
    n += 1
if 'device_->CreateTexture2D(&fd, nullptr, &flowTex11_[i])' in s:
    s = s.replace('device_->CreateTexture2D(&fd, nullptr, &flowTex11_[i])',
                  'device11_->CreateTexture2D(&fd, nullptr, &flowTex11_[i])')
    n += 1
if 'compose_.setFlowHandle(' in s:
    s = s.replace('compose_.setFlowHandle(0, flowTexNt_[0]);', 'compose_.bindFlowHandle(0, flowTexNt_[0]);')
    s = s.replace('compose_.setFlowHandle(1, flowTexNt_[1]);', 'compose_.bindFlowHandle(1, flowTexNt_[1]);')
    n += 1
if 'ring_.wireCaptureFence' in s:
    old = '                if (!ring_.wireCaptureFence(specNow->fenceHandle)) composeReady_ = false;'
    new = '''                {
                    ID3D12Fence* capF = nullptr;
                    if (SUCCEEDED(compose12owned_->OpenSharedHandle(
                            specNow->fenceHandle, IID_PPV_ARGS(&capF)))) {
                        compose_.bindCaptureFence(capF);
                    } else {
                        composeReady_ = false;
                    }
                }'''
    s = s.replace(old, new)
    n += 1
if 'of11_.registerResource(ring_.slotTexture(slot),\n                                                           &inReg12_[slot])' in s:
    s = s.replace('&inReg12_[slot]', '&ofReg12_[slot]')
    n += 1
if 'in.inputFrame = inReg12_[got.ticket.slot];' in s:
    s = s.replace('in.inputFrame = inReg12_[got.ticket.slot];', 'in.inputFrame = ofReg12_[got.ticket.slot];')
    s = s.replace('in.referenceFrame = inReg12_[nvPrev_.slot];', 'in.referenceFrame = ofReg12_[nvPrev_.slot];')
    n += 1
if 'bool inReg12_[xs::SlotRing::kSlots] = {};' in s:
    s = s.replace('    bool inReg12_[xs::SlotRing::kSlots] = {};\n    xs::flow11::NvOFGPUBufferHandle regFlow11_[2] = {};',
                  '    xs::flow11::NvOFGPUBufferHandle ofReg12_[xs::SlotRing::kSlots] = {};\n    xs::flow11::NvOFGPUBufferHandle regFlow11_[2] = {};')
    n += 1

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('engine_app fixes:', n)
