# FindBRPC.cmake —— Apache BRPC 不提供 CMake config 包（只装 brpc.pc），
# find_package(BRPC) 依赖本文件。W3 工程脚手架原样复用。
#
# 安装布局（cmake --install 到 /usr/local）：
#   include/brpc/*.h
#   lib/libbrpc.a          （默认静态；shared 库名为 libbrpc-shared.so，本项目用静态）

find_path(BRPC_INCLUDE_DIR
    NAMES brpc/server.h
    HINTS /usr/local/include /usr/include
)

find_library(BRPC_LIBRARY
    NAMES brpc
    HINTS /usr/local/lib /usr/lib
)

# 静态链接 libbrpc.a 时的传递依赖（brpc.pc Libs.private 全量：
# -lprotoc -lleveldb -lgflags -lprotobuf -lssl -lcrypto -lz -ldl -lrt）
# 顺序要求：gflags 必须在 brpc 之后（链接器从左到右解析符号）。
find_library(BRPC_LEVELDB_LIBRARY NAMES leveldb)
find_library(BRPC_SSL_LIBRARY NAMES ssl)
find_library(BRPC_CRYPTO_LIBRARY NAMES crypto)
find_library(BRPC_Z_LIBRARY NAMES z)
find_library(BRPC_PROTOC_LIBRARY NAMES protoc)
# ADR-0005 纪律 2：凡以库形态（libcompress_client.so）消费 brpc 的场合，gflags 必须静态内嵌——
# 共享 libgflags 只有一张进程级 flag 注册表，.so 内嵌的 brpc 与宿主内嵌的 brpc 都会注册同名
# flag → 双注册 abort（client_core_test 曾实测触发）。静态内嵌 + --exclude-libs 后注册表私有，
# 与宿主彻底解耦。二进制（master/server/测试）内嵌静态 gflags 同样无害。
find_library(BRPC_GFLAGS_STATIC_LIBRARY NAMES libgflags.a
    HINTS /home/rynnli/deps/gflags/lib /usr/local/lib /usr/lib/x86_64-linux-gnu
)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(BRPC
    REQUIRED_VARS BRPC_LIBRARY BRPC_INCLUDE_DIR
                  BRPC_LEVELDB_LIBRARY BRPC_SSL_LIBRARY
                  BRPC_CRYPTO_LIBRARY BRPC_Z_LIBRARY
                  BRPC_GFLAGS_STATIC_LIBRARY
)

if(BRPC_FOUND AND NOT TARGET BRPC::brpc)
    add_library(BRPC::brpc UNKNOWN IMPORTED)
    set_target_properties(BRPC::brpc PROPERTIES
        IMPORTED_LOCATION "${BRPC_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${BRPC_INCLUDE_DIR}"
        INTERFACE_LINK_LIBRARIES
            "${BRPC_LEVELDB_LIBRARY};${BRPC_SSL_LIBRARY};${BRPC_CRYPTO_LIBRARY};${BRPC_Z_LIBRARY};${BRPC_PROTOC_LIBRARY};protobuf;dl;rt;${BRPC_GFLAGS_STATIC_LIBRARY}"
    )
endif()

mark_as_advanced(BRPC_INCLUDE_DIR BRPC_LIBRARY
    BRPC_LEVELDB_LIBRARY BRPC_SSL_LIBRARY BRPC_CRYPTO_LIBRARY BRPC_Z_LIBRARY)
