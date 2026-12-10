// 过渡兼容垫片（票 13/14，内部使用，不随 .so 交付）：using Options = ClientOptions 仅供
// week5 既有调用点过渡，不携带 server/master 字段，跨角色误用在编译期即失败。
#pragma once

#include "compress/client_options.h"

namespace compress {

using Options = ClientOptions;

}  // namespace compress
