find_package(GTest REQUIRED)
find_package(Threads REQUIRED)

add_executable(proto_smoke_test proto_smoke_test.cc)
target_link_libraries(proto_smoke_test PRIVATE compress_proto GTest::gtest GTest::gtest_main)
add_test(NAME proto_smoke COMMAND proto_smoke_test)

add_executable(codec_test codec_test.cc)
target_link_libraries(codec_test PRIVATE compress_codec GTest::gtest GTest::gtest_main)
add_test(NAME codec COMMAND codec_test)

add_executable(header_test header_test.cc)
target_link_libraries(header_test PRIVATE compress_meta GTest::gtest GTest::gtest_main)
add_test(NAME header COMMAND header_test)

add_executable(task_queue_test task_queue_test.cc)
target_link_libraries(task_queue_test PRIVATE compress_client_testing GTest::gtest GTest::gtest_main)
add_test(NAME task_queue COMMAND task_queue_test)

add_executable(server_list_cache_test server_list_cache_test.cc)
target_link_libraries(server_list_cache_test PRIVATE compress_client_testing GTest::gtest GTest::gtest_main)
add_test(NAME server_list_cache COMMAND server_list_cache_test)

# 票 02 CP2：列表同步线程对进程内真 master（收敛/空采纳/沿用/收缩/重启恢复/线程循环）
add_executable(server_list_syncer_test server_list_syncer_test.cc)
target_link_libraries(server_list_syncer_test PRIVATE compress_client_testing master_core GTest::gtest GTest::gtest_main)
add_test(NAME server_list_syncer COMMAND server_list_syncer_test)

add_executable(atomic_replacer_test atomic_replacer_test.cc)
target_link_libraries(atomic_replacer_test PRIVATE compress_meta GTest::gtest GTest::gtest_main)
add_test(NAME atomic_replacer COMMAND atomic_replacer_test)

# CP1：ServerManager 纯逻辑（四态流转 + 快照语义 + 并发不变量 + 判死扫描线程）。
# 注：本 target 经 bvar 链接 BRPC，TSAN 对链接 BRPC 的目标无判别力（票 05 欠账节），
# TSAN 验证仅适用于不链 BRPC 的纯 std 构建。
add_executable(server_manager_test server_manager_test.cc
    ../src/master/server_manager.cpp)
target_include_directories(server_manager_test PRIVATE ../src/master)
target_link_libraries(server_manager_test PRIVATE BRPC::brpc GTest::gtest GTest::gtest_main Threads::Threads)
add_test(NAME server_manager COMMAND server_manager_test)

# CP3：BRPC 服务端填肉——端到端列表流转（注册→出现→刷新→TTL 消失）
add_executable(master_smoke_test master_smoke_test.cc)
target_link_libraries(master_smoke_test PRIVATE master_core GTest::gtest GTest::gtest_main)
add_test(NAME master_smoke COMMAND master_smoke_test)

# CP4：Compress 端点接线（延迟 done + WorkerPool；同进程回环）
add_executable(server_compress_test server_compress_test.cc)
target_include_directories(server_compress_test PRIVATE ../src/server)
target_link_libraries(server_compress_test PRIVATE server_core GTest::gtest GTest::gtest_main)
add_test(NAME server_compress COMMAND server_compress_test)

# 票 03 CP1：单块压缩管线端到端（in-process 真 server + 真 codec + tmp 目录 mock 存储）
add_executable(compress_pipeline_test compress_pipeline_test.cc)
target_include_directories(compress_pipeline_test PRIVATE ../src/server)
target_link_libraries(compress_pipeline_test PRIVATE compress_client_testing compress_meta server_core GTest::gtest GTest::gtest_main)
add_test(NAME compress_pipeline COMMAND compress_pipeline_test)

# 票 03 CP4：ClientCore 生命周期 + .tmp 启动清扫（W4 票 06 移交）
add_executable(client_core_test client_core_test.cc)
target_link_libraries(client_core_test PRIVATE compress_client GTest::gtest GTest::gtest_main)
add_test(NAME client_core COMMAND client_core_test)

# 票 05 CP1：读路径——直通/解压/随机定位/命中 Bump
add_executable(read_path_test read_path_test.cc)
target_link_libraries(read_path_test PRIVATE compress_client_testing GTest::gtest GTest::gtest_main)
add_test(NAME read_path COMMAND read_path_test)

# 票 04 CP1：三态判定纯逻辑 + 文件头状态探测
add_executable(cold_scanner_test cold_scanner_test.cc)
target_link_libraries(cold_scanner_test PRIVATE compress_client_testing GTest::gtest GTest::gtest_main)
add_test(NAME cold_scanner COMMAND cold_scanner_test)

# 票 04 CP3：executor 线程包装 + Done 回归 + 扫描到替换端到端
add_executable(compress_executor_test compress_executor_test.cc)
target_link_libraries(compress_executor_test PRIVATE compress_client_testing compress_codec compress_meta compress_proto GTest::gtest GTest::gtest_main)
add_test(NAME compress_executor COMMAND compress_executor_test)

# CP5：心跳客户端（真 master 服务端 + reporter 被测件）
add_executable(heartbeat_reporter_test heartbeat_reporter_test.cc)
target_include_directories(heartbeat_reporter_test PRIVATE ../src/server ../src/master)
target_link_libraries(heartbeat_reporter_test PRIVATE server_core master_core GTest::gtest GTest::gtest_main)
add_test(NAME heartbeat_reporter COMMAND heartbeat_reporter_test)

# CP6：ServerRuntime 组合根端到端（真 master + 真 server 同进程）
add_executable(server_runtime_test server_runtime_test.cc)
target_include_directories(server_runtime_test PRIVATE ../src/server ../src/master)
target_link_libraries(server_runtime_test PRIVATE server_core master_core GTest::gtest GTest::gtest_main)
add_test(NAME server_runtime COMMAND server_runtime_test)

# 票 07 CP7.1：查询 harness + 多实例烟测（ctest 走快进参数，验收人工跑标准参数）
add_executable(smoke_query smoke_query.cc)
target_link_libraries(smoke_query PRIVATE compress_proto BRPC::brpc)

# 票 02 CP3：长驻 client 探针（真实进程边界 + 跨故障窗口活缓存，逐拍打印 SYNC ok/fail）
add_executable(smoke_client_probe smoke_client_probe.cc)
target_link_libraries(smoke_client_probe PRIVATE compress_client_testing)  # 探针直用 ServerListSyncer 内部类，经测试替身链；.so 边界宿主侧由 smoke_client_host 覆盖

# ç¥¨ 06 CP1ï¼ä¸æ¹èè°å®¿ä¸»ï¼mock datanode=ç®å½+stat ééå¨ï¼å¶ä½å¨çï¼
add_executable(smoke_client_host smoke_client_host.cc)
target_link_libraries(smoke_client_host PRIVATE compress_client)

# CP6：心跳负载取样（CPU 增量 / MEM 余量，reader 注入可测）
add_executable(load_sampler_test load_sampler_test.cc)
target_include_directories(load_sampler_test PRIVATE ../src/server)
target_link_libraries(load_sampler_test PRIVATE server_core GTest::gtest GTest::gtest_main)
add_test(NAME load_sampler COMMAND load_sampler_test)
# 票 07 CP7.2：storm 格工具（手动运行，不进 ctest——压测时长与观测节奏由人掌控）
add_executable(storm_client storm_client.cc)
target_link_libraries(storm_client PRIVATE compress_proto BRPC::brpc)

add_test(NAME multi_instance_smoke
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/smoke_multi_instance.sh --build-dir ${CMAKE_BINARY_DIR})
set_tests_properties(multi_instance_smoke PROPERTIES
  ENVIRONMENT "SMOKE_FAST=1"
  TIMEOUT 120
  LABELS smoke)

# 票 02 CP3：client 列表同步四幕烟测（收敛→收缩→沿用→恢复）
add_test(NAME client_sync_smoke
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/smoke_client_sync.sh --build-dir ${CMAKE_BINARY_DIR})
set_tests_properties(client_sync_smoke PROPERTIES
  ENVIRONMENT "SMOKE_FAST=1"
  TIMEOUT 120
  LABELS smoke)

# 票 06 CP1：三方联调主链路（真 master+2 server+真 client 宿主，mock 仅块存储目录）
add_test(NAME client_pipeline_smoke
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/smoke_client_pipeline.sh --build-dir ${CMAKE_BINARY_DIR})
set_tests_properties(client_pipeline_smoke PROPERTIES
  ENVIRONMENT "SMOKE_FAST=1"
  TIMEOUT 120
  LABELS smoke)

# 票 06 CP2：异常三幕（杀 server 改投 / 杀 client 清扫 / master 重启恢复）
add_test(NAME client_chaos_smoke
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/smoke_client_chaos.sh --build-dir ${CMAKE_BINARY_DIR})
set_tests_properties(client_chaos_smoke PROPERTIES
  ENVIRONMENT "SMOKE_FAST=1"
  TIMEOUT 180
  LABELS smoke)
