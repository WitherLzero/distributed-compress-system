// 过渡伞头（票 13 迁移期）：按角色拆分的配置已迁至 client_options.h / server_options.h /
// master_options.h；新代码请直接包含对应角色头。using Options = ClientOptions 仅供
// week5 既有宿主调用点过渡，不携带 server/master 字段，跨角色误用在编译期即失败。
#pragma once

#include "compress/client_options.h"
#include "compress/master_options.h"
#include "compress/server_options.h"

namespace compress {

using Options = ClientOptions;

}  // namespace compress
