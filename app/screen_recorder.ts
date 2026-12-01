// F9 录屏（A1-②）：页面侧 MediaRecorder 录"增强画面 + Xbox 原声轨"。
//
// 客观约束：本工具是 CDP 注入形态，没有 Electron 主进程的 desktopCapturer
// 特权——屏幕源走标准 getDisplayMedia（用户授权一次），写盘走结束下载。
// 音频轨从登记的 WebRTC 连接里克隆（只录 Xbox 原声，不混系统杂音）。
//
// 输出：webm（vp9/h264 + opus，按浏览器支持择优），文件名 XS_RECORD_<ts>.webm。

/** 页面侧注入脚本（幂等）。提供 __xsRec.start/stop/state。 */
export function screenRecorderScript(): string {
  return `
(function () {
  'use strict';
  if (window.__xsRec) return 'already';

  var rec = { recorder: null, chunks: [], desktop: null, audioTrack: null,
              startMs: 0, timer: null, stopping: false };

  function pickMime() {
    var cands = ['video/webm;codecs=h264,opus', 'video/webm;codecs=vp9,opus', 'video/webm'];
    for (var i = 0; i < cands.length; ++i) {
      try {
        if (MediaRecorder.isTypeSupported && MediaRecorder.isTypeSupported(cands[i])) return cands[i];
      } catch (e) {}
    }
    return '';
  }

  // Xbox 原声：登记的 WebRTC 连接里克隆音频轨；退而求其次找页面媒体的音轨。
  function cloneXboxAudio() {
    var peers = (window.__xsLink && window.__xsLink.peers) || [];
    for (var i = 0; i < peers.length; ++i) {
      if (peers[i].connectionState === 'closed') continue;
      try {
        var rs = peers[i].getReceivers() || [];
        for (var j = 0; j < rs.length; ++j) {
          var t = rs[j].track;
          if (t && t.kind === 'audio' && t.readyState === 'live') return t.clone();
        }
      } catch (e) {}
    }
    var els = document.querySelectorAll('audio, video');
    for (var k = 0; k < els.length; ++k) {
      // 优先解绑时保存的原始音画流；退化到当前 srcObject
      var s = els[k].__rawXsStream || els[k].srcObject;
      if (s instanceof MediaStream) {
        var at = s.getAudioTracks();
        for (var m = 0; m < at.length; ++m)
          if (at[m].readyState === 'live') return at[m].clone();
      }
    }
    return null;
  }

  function notify() {
    var st = window.__xsRec.state();
    try { window.__xsHost(JSON.stringify({ _recState: st })); } catch (e) {}
  }

  window.__xsRec = {
    state: function () {
      return {
        active: !!rec.recorder,
        seconds: rec.recorder ? Math.max(0, Math.floor((Date.now() - rec.startMs) / 1000)) : 0,
      };
    },
    start: function () {
      if (rec.recorder) return Promise.resolve({ ok: true, already: true });
      var audioTrack = cloneXboxAudio();
      return navigator.mediaDevices.getDisplayMedia({
        video: { frameRate: 60 },
        audio: false, // 只录 Xbox 原声（克隆轨），不混系统声
      }).then(function (desktop) {
        rec.desktop = desktop;
        var tracks = desktop.getVideoTracks();
        if (!tracks.length) throw new Error('no video track');
        if (audioTrack) rec.audioTrack = audioTrack;
        var stream = new MediaStream(audioTrack ? [tracks[0], audioTrack] : [tracks[0]]);
        var mime = pickMime();
        var r = new MediaRecorder(stream, mime
          ? { mimeType: mime, videoBitsPerSecond: 20000000, audioBitsPerSecond: 192000 }
          : { videoBitsPerSecond: 20000000 });
        rec.chunks = [];
        r.ondataavailable = function (ev) {
          if (ev.data && ev.data.size) rec.chunks.push(ev.data);
        };
        // 用户在共享条上点"停止共享"= 视频轨 ended → 自动收尾保存
        tracks[0].addEventListener('ended', function () { window.__xsRec.stop(); });
        r.start(1000);
        rec.recorder = r;
        rec.startMs = Date.now();
        rec.timer = setInterval(notify, 1000);
        notify();
        return { ok: true, withAudio: !!audioTrack };
      }).catch(function (e) {
        return { ok: false, error: String(e && e.message || e) };
      });
    },
    stop: function () {
      return new Promise(function (resolve) {
        var r = rec.recorder;
        if (!r) { resolve({ ok: false, error: 'not recording' }); return; }
        if (rec.stopping) { resolve({ ok: false, error: 'stopping' }); return; }
        rec.stopping = true; // 双击守卫：第二轮 onstop 会产出空文件下载
        clearInterval(rec.timer);
        var secs = Math.max(0, Math.floor((Date.now() - rec.startMs) / 1000));
        r.onstop = function () {
          try { rec.desktop && rec.desktop.getTracks().forEach(function (t) { t.stop(); }); } catch (e) {}
          try { rec.audioTrack && rec.audioTrack.stop(); } catch (e) {}
          var blob = new Blob(rec.chunks, { type: r.mimeType || 'video/webm' });
          rec.chunks = [];
          rec.recorder = null; rec.desktop = null; rec.audioTrack = null;
          rec.stopping = false;
          var ext = (r.mimeType || '').indexOf('mp4') >= 0 ? 'mp4' : 'webm';
          var name = 'XS_RECORD_' + new Date().toISOString().replace(/[-:T]/g, '').slice(0, 14) + '.' + ext;
          try {
            var url = URL.createObjectURL(blob);
            var a = document.createElement('a');
            a.href = url; a.download = name;
            document.documentElement.appendChild(a); a.click(); a.remove();
            setTimeout(function () { URL.revokeObjectURL(url); }, 10000);
          } catch (e) { /* 下载失败：数据仍在 blob，不影响收尾 */ }
          notify();
          resolve({ ok: true, seconds: secs, sizeMB: Math.round(blob.size / 1048576 * 10) / 10,
                    fileName: name });
        };
        try { r.stop(); } catch (e) { r.onstop(); }
      });
    },
  };
  return 'installed';
})()
`;
}
