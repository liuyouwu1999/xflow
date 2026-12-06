// xflow — 版本常量。CI Release 由 tag 注入，开发构建用此默认值。
#pragma once

// 当前版本由用户定为 1.0.0.0（4 段：major.minor.patch.build）。
// CI 在 tag 构建时用 -DXS_VERSION=<tag 去掉 v> 覆盖；本地不传时用下面的默认值。
#ifndef XS_VERSION
#define XS_VERSION "1.0.0.3"
#endif
