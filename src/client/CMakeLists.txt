# 目标形态为共享库（宿主以动态库形式载入 client）。
# 票 08：§7.2 client 侧类声明骨架落源（声明冻结，方法定义随 W4/W5 填肉）。
add_library(compress_client SHARED
    block_meta_view.cpp
    brpc_rpc_adapter.cpp
    client_core.cpp
    cold_scanner.cpp
    compress_executor.cpp
    read_path.cpp
    compress_pipeline.cpp
    remote_file_accessor.cpp
    server_list_syncer.cpp
)
# header-only 公共头的 include 传染；syncer 头含 brpc/channel.h、std::thread → brpc/Threads 随 PUBLIC 传染
target_link_libraries(compress_client PUBLIC compress_api BRPC::brpc Threads::Threads)
target_link_libraries(compress_client PRIVATE compress_proto compress_meta compress_codec)   # pb 只出现在 .cpp；meta=文件头/原子替换、codec=读回校验解压（票 03）
