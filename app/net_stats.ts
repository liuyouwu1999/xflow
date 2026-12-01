// 串流网络统计（注入页面侧）：登记页面的 RTCPeerConnection，__xsNetStats() 每次调用采一次
// getStats，和上一次采样差分（ui_logic.netStatsDelta）得到码率 / 丢包 / 卡顿。
//
// 返回 Promise<NetStatsView | null>（null = 还没有连接或采样失败）。应用层 evaluate 带
// awaitPromise，直接拿对象——此前应用层对返回的 Promise 做了 JSON.stringify，拿到的永远是
// 空对象；且码率读了不存在的 bytesPerSecond 字段，恒为 0。
//
// 必须在播放器建立连接之前装好钩子才能登记到连接：attach 时对当前文档注入一次，并用
// Page.addScriptToEvaluateOnNewDocument 让之后每个新文档在页面脚本之前先装上（应用层做）。
import { fnSource } from './inject.ts';
import { netStatsDelta } from './ui_logic.ts';

/** 生成注入脚本（幂等：重复注入只替换采样器，钩子只装一次）。 */
export function netStatsScript(): string {
  return `
(function () {
  'use strict';
  var L = window.__xsNet = window.__xsNet || { conns: [], prev: null, hooked: false };
  var netStatsDelta = ${fnSource(netStatsDelta)};
  if (!L.hooked) {
    L.hooked = true;
    var OrigPC = window.RTCPeerConnection || window.webkitRTCPeerConnection;
    if (OrigPC) {
      var Patched = function (cfg) {
        var pc = new OrigPC(cfg);
        L.conns.push(pc);
        pc.addEventListener('connectionstatechange', function () {
          if (pc.connectionState === 'closed' || pc.connectionState === 'failed') {
            L.conns = L.conns.filter(function (x) { return x !== pc; });
          }
        });
        return pc;
      };
      Patched.prototype = OrigPC.prototype;
      ['generateCertificate', 'getDefaultIceServers'].forEach(function (k) {
        if (OrigPC[k]) Patched[k] = OrigPC[k].bind(OrigPC);
      });
      window.RTCPeerConnection = Patched;
      if (window.webkitRTCPeerConnection === OrigPC) window.webkitRTCPeerConnection = Patched;
    }
  }
  // 一份 getStats 报告里挑：视频 inbound-rtp（多路时取字节最多的那路）+ 被选中的候选对往返时延
  function pick(stats) {
    var rttMs = 0, video = null;
    stats.forEach(function (r) {
      if (r.type === 'candidate-pair' && r.state === 'succeeded' &&
          (r.nominated || r.selected) && r.currentRoundTripTime != null) {
        rttMs = Math.round(r.currentRoundTripTime * 10000) / 10;
      }
      if (r.type === 'inbound-rtp' && (r.kind === 'video' || r.mediaType === 'video')) {
        if (!video || (r.bytesReceived || 0) > (video.bytesReceived || 0)) video = r;
      }
    });
    if (!video) return null;
    return {
      t: 0,
      bytes: video.bytesReceived || 0,
      recv: video.packetsReceived || 0,
      lost: video.packetsLost || 0,
      freeze: video.freezeCount || 0,
      dropped: video.framesDropped || 0,
      decoded: video.framesDecoded || 0,
      decodeTime: video.totalDecodeTime || 0,
      rttMs: rttMs,
      jitterMs: Math.round((video.jitter || 0) * 10000) / 10,
      fps: Math.round(video.framesPerSecond || 0),
      w: video.frameWidth || 0,
      h: video.frameHeight || 0,
    };
  }
  window.__xsNetStats = function () {
    var conns = L.conns.slice();
    if (!conns.length) { L.prev = null; return Promise.resolve(null); }
    var now = performance.now();
    return Promise.all(conns.map(function (pc) {
      return pc.getStats().then(function (stats) { return pick(stats); }).catch(function () { return null; });
    })).then(function (list) {
      var cur = null;
      for (var i = 0; i < list.length; ++i) {
        if (list[i] && (!cur || list[i].bytes > cur.bytes)) cur = list[i];
      }
      if (!cur) { L.prev = null; return null; }
      cur.t = now;
      var view = netStatsDelta(L.prev, cur);
      L.prev = cur;
      return view;
    });
  };
  return 'installed';
})()
`;
}
