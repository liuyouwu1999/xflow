// 串流链路降延迟注入（A1-①）：页面侧四个钩子，CDP Runtime.evaluate 注入，零引擎依赖。
//
// 解决串流链路的四大延迟瓶颈：jitter buffer / 唇同步扣押 /
// play 风暴 / 手柄队列积压。实现全部自写（零代码移植）：
//   1. WebRTC 接收缓冲档位：playoutDelayHint / jitterBufferTarget 按档位压低
//      （视频可 0ms 直出；音频保 4ms 底噪防爆音）
//   2. 音画解绑：拦截 <video>.srcObject，视频轨剥离成独立 MediaStream——
//      解除 Chromium RtpStreamsSynchronizer 的唇同步扣押（15~35ms）
//   3. play() 风暴拦截：已在播放的 video 重复 play() 直接返回 resolved promise
//   4. 手柄瞬发（尽力而为）：探测播放器实例（React fiber）→ inputChannel 单槽
//      最新态覆盖（消除队列积压）+ 1ms 事件级瞬发 + 2ms 顶层采样。探测不到 =
//      不生效，window.__xsLink.armed=false 如实上报。
//
// 幂等：重复注入只更新 __xsLinkCfg 并对活连接重放档位；钩子只装一次。
export type LinkJitterMode = 'zero' | 'ultra' | 'wifi6' | 'balanced' | 'default';

export interface LinkLatencyConfig {
  mode: LinkJitterMode;
  avUnbind: boolean;
  turboGamepad: boolean;
}

export const DEFAULT_LINK: LinkLatencyConfig = {
  mode: 'zero', // 默认档：0ms 零缓冲直通
  avUnbind: true,
  turboGamepad: true,
};

export function isLinkJitterMode(v: unknown): v is LinkJitterMode {
  return v === 'zero' || v === 'ultra' || v === 'wifi6' || v === 'balanced' || v === 'default';
}

export function normalizeLink(patch: Partial<LinkLatencyConfig>): LinkLatencyConfig {
  return {
    mode: isLinkJitterMode(patch.mode) ? patch.mode : DEFAULT_LINK.mode,
    avUnbind: typeof patch.avUnbind === 'boolean' ? patch.avUnbind : DEFAULT_LINK.avUnbind,
    turboGamepad:
      typeof patch.turboGamepad === 'boolean' ? patch.turboGamepad : DEFAULT_LINK.turboGamepad,
  };
}

/** 生成注入脚本（幂等；Runtime.evaluate 直接执行）。 */
export function linkLatencyScript(cfg: LinkLatencyConfig): string {
  const mode = cfg.mode;
  const avUnbind = cfg.avUnbind ? 'true' : 'false';
  const turbo = cfg.turboGamepad ? 'true' : 'false';
  return `
(function () {
  'use strict';
  var L = window.__xsLink = window.__xsLink
        || { peers: [], videos: [], armed: false, playerFound: false };
  window.__xsLinkCfg = { mode: '${mode}', avUnbind: ${avUnbind}, turboGamepad: ${turbo} };
  var TARGETS = { zero: 0, ultra: 2, wifi6: 8, balanced: 20, default: null };
  var TARGET = TARGETS['${mode}'];

  function applyReceiver(r) {
    try {
      if (TARGET == null) {
        if ('playoutDelayHint' in r) r.playoutDelayHint = null;
        if ('jitterBufferTarget' in r) r.jitterBufferTarget = null;
        return;
      }
      var isVideo = r.track && r.track.kind === 'video';
      var ms = isVideo ? TARGET : Math.max(TARGET, 4); // 音频 4ms 底噪防爆音
      if ('playoutDelayHint' in r) r.playoutDelayHint = ms / 1000.0;
      if ('jitterBufferTarget' in r) r.jitterBufferTarget = ms;
    } catch (e) { /* 兼容只读实现 */ }
  }
  function applyAll(pc) {
    try { (pc.getReceivers() || []).forEach(applyReceiver); } catch (e) {}
  }

  if (!window.__xsLinkHooked) {
    window.__xsLinkHooked = true;

    // 1) RTCPeerConnection 包装：新连接登记 + track/连接态变化时重放档位
    var OrigPC = window.RTCPeerConnection;
    if (OrigPC) {
      var Patched = function (cfg) {
        var pc = new OrigPC(cfg);
        L.peers.push(pc);
        pc.addEventListener('track', function () { applyAll(pc); });
        pc.addEventListener('connectionstatechange', function () {
          if (pc.connectionState === 'closed' || pc.connectionState === 'failed') {
            L.peers = L.peers.filter(function (x) { return x !== pc; });
          } else {
            applyAll(pc);
          }
        });
        return pc;
      };
      Patched.prototype = OrigPC.prototype;
      ['generateCertificate', 'getDefaultIceServers'].forEach(function (k) {
        if (OrigPC[k]) Patched[k] = OrigPC[k].bind(OrigPC);
      });
      window.RTCPeerConnection = Patched;
    }

    // 3) play() 风暴拦截（页面播放器每 4ms 调一次 play；已在播就别再进媒体线程）
    var origPlay = HTMLVideoElement.prototype.play;
    HTMLVideoElement.prototype.play = function () {
      if (!this.paused && !this.ended && this.readyState >= 2) return Promise.resolve();
      return origPlay.call(this);
    };

    // 2) srcObject 拦截：音画解绑（视频轨剥离成独立 MediaStream）
    var desc = Object.getOwnPropertyDescriptor(HTMLMediaElement.prototype, 'srcObject')
            || Object.getOwnPropertyDescriptor(HTMLVideoElement.prototype, 'srcObject');
    if (desc && desc.set && desc.get) {
      var origGet = desc.get, origSet = desc.set;
      Object.defineProperty(HTMLVideoElement.prototype, 'srcObject', {
        configurable: true, enumerable: true,
        get: function () { return origGet.call(this); },
        set: function (v) {
          try {
            if (v && window.MediaStream && v instanceof MediaStream && window.__xsLinkCfg.avUnbind) {
              var vt = v.getVideoTracks();
              if (vt.length) {
                if (L.videos.indexOf(this) < 0) L.videos.push(this); // 去重（防无界增长）
                this.__rawXsStream = v; // 原始音画流（录屏克隆 Xbox 原声的兜底源）
                origSet.call(this, new MediaStream(vt));
                return;
              }
            }
          } catch (e) { /* 解绑失败不阻断播放 */ }
          origSet.call(this, v);
        },
      });
    }
  }

  // 对活连接重放当前档位（换档即时生效）
  L.peers.forEach(applyAll);

  // 4) 手柄瞬发（尽力而为）：探测播放器实例 → inputChannel 钩子
  //    播放器实例在 React state 里（new xStreamingPlayer('videoHolder',…)），不在 window。
  //    沿 videoHolder 的 React fiber 链找带 getChannelProcessor 的对象；找不到就不生效。
  if (window.__xsLinkCfg.turboGamepad && !L.armed) {
    try {
      var holder = document.getElementById('videoHolder');
      var el = holder;
      var fiberKey = null;
      for (var i = 0; i < 4 && el && !fiberKey; ++i) {
        var keys = Object.keys(el);
        for (var k = 0; k < keys.length; ++k) {
          if (keys[k].indexOf('__reactFiber$') === 0 || keys[k].indexOf('__reactInternal$') === 0) {
            fiberKey = keys[k]; break;
          }
        }
        el = el.parentElement;
      }
      var found = null;
      if (fiberKey && holder) {
        var fiber = holder[fiberKey];
        var depth = 0;
        while (fiber && depth < 80 && !found) {
          // 该组件的 state 链与 props 里找播放器实例（带 getChannelProcessor 的对象）
          var st = fiber.memoizedState;
          var hop = 0;
          while (st && hop < 30 && !found) {
            var cand = st.memoizedState;
            if (cand && typeof cand.getChannelProcessor === 'function') { found = cand; break; }
            st = st.next; ++hop;
          }
          var pr = fiber.memoizedProps;
          if (pr && typeof pr.getChannelProcessor === 'function') found = pr;
          fiber = fiber.return; ++depth;
        }
      }
      L.playerFound = !!found;
      if (found) {
        var ch = found.getChannelProcessor('input');
        if (ch && !ch.__xsTurbo) {
          ch.__xsTurbo = true;
          var origQueue = ch.queueGamepadState.bind(ch);
          var lastBy = {}, lastFlush = 0;
          var DIGITAL = ['A','B','X','Y','View','Menu','LeftThumbstick','RightThumbstick',
                         'DPadUp','DPadDown','DPadLeft','DPadRight','PageUp','PageDown',
                         'LeftTrigger','RightTrigger'];
          var ANALOG = ['LeftThumbXAxis','LeftThumbYAxis','RightThumbXAxis','RightThumbYAxis'];
          function delta(prev, next) {
            if (!prev || !next) return true;
            for (var i = 0; i < DIGITAL.length; ++i)
              if ((prev[DIGITAL[i]] || 0) !== (next[DIGITAL[i]] || 0)) return true;
            for (var j = 0; j < ANALOG.length; ++j)
              if (Math.abs((prev[ANALOG[j]] || 0) - (next[ANALOG[j]] || 0)) >= 0.008) return true;
            return false;
          }
          function instantFlush() {
            var dc = found.getChannel && found.getChannel('input');
            if (!dc || dc.readyState !== 'open') return false;
            var gq = ch.getGamepadQueue(), pq = ch.getPointerQueue(),
                mq = ch.getMouseQueue(), kq = ch.getKeyboardQueue();
            if (!gq.length && !pq.length && !mq.length && !kq.length) return false;
            var pkt = ch._createInputPacket(2, ch.getMetadataQueue(), gq, pq, mq, kq);
            ch._metadataFps && ch._metadataFps.count && ch._metadataFps.count();
            ch.send(pkt);
            return true;
          }
          // 内部 API 依赖清单：ch._gamepadFrames / getGamepadQueue / getPointerQueue /
          // getMouseQueue / getKeyboardQueue / _createInputPacket / send / _metadataFps。
          // 任何一处不成立 → 降级回原实现（宁可瞬发不生效，绝不打断页面输入链）。
          ch.queueGamepadState = function (input) {
            try {
            if (!input) return 0;
            if (!window.__xsLinkCfg.turboGamepad || !ch._gamepadFrames
                || typeof ch._createInputPacket !== 'function'
                || typeof ch.getGamepadQueue !== 'function') return origQueue(input);
            var idx = Number(input.GamepadIndex) || 0;
            var frames = ch._gamepadFrames, rep = false;
            for (var i = 0; i < frames.length; ++i) {
              if ((Number(frames[i] && frames[i].GamepadIndex) || 0) === idx) {
                frames[i] = input; rep = true; break; // 单槽最新态：绝不堆积旧帧
              }
            }
            if (!rep) frames.push(input);
            var now = performance.now();
            if (now - lastFlush >= 1.0 && delta(lastBy[idx], input)) {
              if (instantFlush()) { lastBy[idx] = Object.assign({}, input); lastFlush = now; }
            }
            return frames.length;
            } catch (e) { return origQueue(input); } // 运行期任何异常：降级原路径
          };
          // 2ms 顶层采样（绕开页面轮询的 4ms 嵌套节流）
          setInterval(function () {
            if (!window.__xsLinkCfg.turboGamepad) return;
            try {
              var dc = found.getChannel && found.getChannel('input');
              if (!dc || dc.readyState !== 'open') return;
              var driver = found._inputDriver;
              if (!driver) return;
              var states = [];
              if (found._gamepad_kernal === 'Native' && window.gpState) states = [window.gpState];
              else if (typeof driver.requestStates === 'function') states = driver.requestStates();
              for (var i = 0; i < states.length; ++i) {
                if (states[i]) ch.queueGamepadState(states[i]);
              }
            } catch (e) { /* 采样失败静默 */ }
          }, 2);
          L.armed = true;
        } else if (ch && ch.__xsTurbo) {
          L.armed = true;
        }
      }
    } catch (e) { /* 探测失败：armed 保持 false（如实上报，不吹牛） */ }
  }
  return JSON.stringify({ mode: window.__xsLinkCfg.mode, armed: !!L.armed,
                          peers: L.peers.length });
})()
`;
}
