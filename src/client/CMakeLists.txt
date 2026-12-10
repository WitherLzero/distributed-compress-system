# 目标形态为共享库（宿主以动态库形式载入 client）。票 08：§7.2 client 侧类声明骨架落源。
set(CLIENT_SOURCES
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

# 同一份目标文件只编译一次，三处消费：
#   compress_client         —— 交付 .so（宿主唯一可见世界 = 动态符号表）
#   compress_client_testing —— 测试静态替身：内部符号不走动态导出，
#                             visibility 不影响静态链接（nm/单测经它接触内部类）
add_library(compress_client_objs OBJECT ${CLIENT_SOURCES})
# header-only 公共头的 include 传染；syncer 头含 brpc/channel.h、std::thread → brpc/Threads 随 PUBLIC 传染
target_link_libraries(compress_client_objs PUBLIC compress_api BRPC::brpc Threads::Threads)
target_link_libraries(compress_client_objs PRIVATE compress_proto compress_meta compress_codec)   # pb 只出现在 .cpp；meta=文件头/原子替换、codec=读回校验解压（票 03）
set_target_properties(compress_client_objs PROPERTIES POSITION_INDEPENDENT_CODE ON)

# PR #4 review I1/Challenge-3 裁决：导出白名单收口。visibility 在编译期作用于目标文件，
# 故属性设在 OBJECT 目标上。默认全藏，仅 COMPRESS_CLIENT_EXPORT 标注（ClientCore/IBlockCatalog/
# Version）进动态符号表。收口前 nm -D 实测 15,130 导出、69% 为 brpc/gflags 第三方符号——
# 宿主链同名组件时符号插排 / gflags 双注册（§6.2.3② dlopen abort 场景）真实可触。
set_target_properties(compress_client_objs PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
set(COMPRESS_CLIENT_VERSION "0.5.0-week5")
target_compile_definitions(compress_client_objs PRIVATE
    COMPRESS_CLIENT_VERSION="${COMPRESS_CLIENT_VERSION}")

add_library(compress_client SHARED $<TARGET_OBJECTS:compress_client_objs>)
# 第三方符号经静态归档链入（brpc/gflags/protobuf/pb.cc），其目标文件编译期未带 hidden，
# -fvisibility=hidden 管不到它们——链接期 --exclude-libs,ALL 把归档符号一律标局部：
# 白名单（COMPRESS_CLIENT_EXPORT）+ 自有目标文件符号照常导出，归档内脏全部留在墙内。
target_link_options(compress_client PRIVATE "-Wl,--exclude-libs,ALL")
target_link_libraries(compress_client PUBLIC compress_api BRPC::brpc Threads::Threads)
target_link_libraries(compress_client PRIVATE compress_proto compress_meta compress_codec)

add_library(compress_client_testing STATIC $<TARGET_OBJECTS:compress_client_objs>)
target_link_libraries(compress_client_testing PUBLIC compress_api BRPC::brpc Threads::Threads)
target_link_libraries(compress_client_testing PRIVATE compress_proto compress_meta compress_codec)
