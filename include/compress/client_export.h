// 动态库导出白名单宏（PR #4 review I1/Challenge-3 裁决）。
// 编译期默认 -fvisibility=hidden 全部隐藏，经本宏标记者才进入动态符号表——
// .so 对宿主暴露的世界 = 防火墙白名单（收口前实测 15,130 导出、69% 为 brpc/gflags
// 第三方符号；宿主链同名组件时符号插排/gflags 双注册真实可触，见 ADR-0005 实施回填）。
#pragma once

#if defined(_WIN32)
#define COMPRESS_CLIENT_EXPORT __declspec(dllexport)
#else
#define COMPRESS_CLIENT_EXPORT __attribute__((visibility("default")))
#endif
