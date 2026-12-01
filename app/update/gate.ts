// 自动检查四门：开关 + 用户同意 + 在线 + 距上次自动检查 ≥24 小时。
// 手动检查不经过这里，也不写 lastAutoCheckAt。

export const AUTO_CHECK_THRESHOLD_MS = 24 * 60 * 60 * 1000;

export interface AutoCheckInput {
  now: number;
  lastAutoCheckAt: number;
  autoEnabled: boolean;
  consent: boolean;
  online: boolean;
}

export function shouldAutoCheck(i: AutoCheckInput): boolean {
  if (!i.autoEnabled || !i.consent || !i.online) return false;
  if (!Number.isFinite(i.now) || !Number.isFinite(i.lastAutoCheckAt)) return false;
  if (i.lastAutoCheckAt <= 0) return true;
  return i.now - i.lastAutoCheckAt >= AUTO_CHECK_THRESHOLD_MS;
}

export function isIgnoredTag(tag: string, skippedTag: string | null | undefined): boolean {
  return !!skippedTag && tag === skippedTag;
}
