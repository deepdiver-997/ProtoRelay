# Production modules. A consumer links the capabilities it actually uses.
# The object-only packaging contract intentionally retains COMMON_SRCS.
if(BUILD_OBJECT_ONLY)
    return()
endif()

function(protorelay_module target)
    add_library(${target} STATIC ${ARGN})
    # BUILD_INTERFACE：构建树内从本仓库 include/ 解析（PROJECT_* 使 add_subdirectory
    # 嵌入也指向本仓库而非消费者根）；INSTALL_INTERFACE：安装包相对 include/。
    target_include_directories(${target} PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    target_include_directories(${target} PRIVATE "${PROJECT_BINARY_DIR}/generated")
    target_compile_features(${target} PUBLIC cxx_std_17)
    target_compile_definitions(${target} PRIVATE ENABLE_INBOUND_DEDUP_CHECK=$<BOOL:${ENABLE_INBOUND_DEDUP_CHECK}>)
    # USE_SSL 语义上横跨框架头文件（server_config_base 等），必须 PUBLIC 传播：
    # 消费者链接这些模块时自动拿到同款宏，保证结构体布局一致（ODS/ABI）。
    if(USE_SSL)
        target_compile_definitions(${target} PUBLIC USE_SSL)
    endif()
    target_link_libraries(${target} PUBLIC protorelay_logging nlohmann_json::nlohmann_json Threads::Threads)
    if(ENABLE_TSAN)
        target_compile_options(${target} PRIVATE -fsanitize=thread -g -O1)
        target_link_options(${target} PUBLIC -fsanitize=thread)
    endif()
    if(ENABLE_ASAN OR ENABLE_ASAN_SERVER)
        target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-sanitize=vptr -fno-sanitize-recover=undefined -g -O1)
        target_link_options(${target} PUBLIC -fsanitize=address,undefined)
    endif()
endfunction()

protorelay_module(protorelay_framework
    src/framework/server_base.cpp
    src/framework/session_base_inst.cpp
    src/framework/fsm/fsm_completion.cpp)
protorelay_module(protorelay_readiness src/framework/net/poll_readiness_waiter.cpp)
# 运行时模块：worker pool（STD/BOOST 二选一）永远在；Asio 的 IO 线程池部分
# 只在 PROTORELAY_BUILD_ASIO_RUNTIME=ON（即 protorelay_asio 存在）时编入。
set(PROTORELAY_RUNTIME_SRCS ${WORKER_SRCS})
if(TARGET protorelay_asio)
    list(APPEND PROTORELAY_RUNTIME_SRCS
        src/framework/thread_pool/io_thread_pool.cpp
        src/framework/thread_pool/io_context_registry.cpp)
endif()
protorelay_module(protorelay_runtime ${PROTORELAY_RUNTIME_SRCS})
if(TARGET protorelay_asio)
    target_link_libraries(protorelay_runtime PUBLIC protorelay_asio)
endif()

# Native (non-Asio) network backend: poller abstraction (kqueue on Apple/BSD,
# epoll on Linux, POSIX poll fallback), IO runtime and plain-TCP transports.
# Parallel optional module — nothing in the production services links it yet;
# the Asio pool remains the default.
set(NATIVE_NET_SRCS
    src/framework/net/native/poller.cpp
    src/framework/net/native/poller_poll.cpp
    src/framework/net/native_runtime.cpp
    src/framework/net/native_stream.cpp
    src/framework/net/native_server_transport.cpp
    src/framework/net/native_client_transport.cpp
    src/framework/net/native_tls_registry.cpp)
if(APPLE OR CMAKE_SYSTEM_NAME MATCHES "BSD")
    list(APPEND NATIVE_NET_SRCS src/framework/net/native/poller_kqueue.cpp)
endif()
if(CMAKE_SYSTEM_NAME MATCHES "Linux")
    list(APPEND NATIVE_NET_SRCS src/framework/net/native/poller_epoll.cpp)
endif()
protorelay_module(protorelay_native_net ${NATIVE_NET_SRCS})
protorelay_module(protorelay_node_link
    src/framework/node/node_link.cpp src/framework/node/node_trust.cpp)
target_link_libraries(protorelay_node_link PUBLIC protorelay_native_net)

# Node link Ed25519 credentials (see include/framework/node/node_auth.h).
# Optional — node_link itself stays OpenSSL-free; without this module callers
# wire their own NodeCredentials sign/verify implementations.
if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
    protorelay_module(protorelay_node_auth src/framework/node/node_auth_ed25519.cpp)
    target_link_libraries(protorelay_node_auth PUBLIC protorelay_node_link OpenSSL::Crypto)
endif()

# Node message protocol: envelopes, controlled source routing, bounded
# forwarding on top of protorelay_node_link. AEAD (AES-256-GCM) for encrypted
# payloads is enabled only when an OpenSSL target exists, mirroring the
# protorelay_native_tls precedent; without it, encrypted sends fail closed.
protorelay_module(protorelay_node_proto src/framework/node/node_proto.cpp)
target_link_libraries(protorelay_node_proto PUBLIC protorelay_node_link)
if(TARGET OpenSSL::Crypto)
    target_compile_definitions(protorelay_node_proto PRIVATE PR_NODE_PROTO_HAVE_OPENSSL_AEAD=1)
    target_link_libraries(protorelay_node_proto PRIVATE OpenSSL::Crypto)
endif()

# Native TLS extension: OpenSSL adapter over protorelay_native_net (see
# include/framework/net/native_tls.h). Optional — without this module every
# native TLS entry point keeps its fail-closed behavior, and builds without
# an OpenSSL target (e.g. contracts-only) never compile it.
if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
    protorelay_module(protorelay_native_tls src/framework/net/native_tls.cpp)
    target_link_libraries(protorelay_native_tls PRIVATE protorelay_native_net OpenSSL::SSL OpenSSL::Crypto)
endif()

# QUIC transport backend (see include/framework/net/quic_transport.h and
# third_party/quic/MANIFEST.md). Optional: compiled only when the vendored
# lsquic + symbol-prefixed BoringSSL artifacts were built in this checkout.
include(${PROJECT_SOURCE_DIR}/cmake/ProtoRelayQuicThirdParty.cmake)
if(PROTORELAY_HAVE_QUIC_THIRD_PARTY)
    protorelay_module(protorelay_quic
        src/framework/net/quic/quic_internal.cpp
        src/framework/net/quic/quic_core.cpp
        src/framework/net/quic/quic_stream.cpp
        src/framework/net/quic/quic_mux_connection.cpp
        src/framework/net/quic/quic_server.cpp
        src/framework/net/quic/quic_client.cpp)
    target_link_libraries(protorelay_quic PRIVATE protorelay_native_net quic_lsquic)
    # <openssl/*.h> must resolve to the vendored (prefixed) headers.
    target_include_directories(protorelay_quic SYSTEM PRIVATE
        ${PROTORELAY_QUIC_THIRD_PARTY_DIR}/boringssl/include
        ${PROTORELAY_QUIC_THIRD_PARTY_DIR}/lsquic/include)
endif()

protorelay_module(protorelay_http
    src/framework/http/message_processor.cpp src/framework/http/http_parser.cpp
    src/framework/http/http_fsm_inst.cpp src/framework/http/http_session_inst.cpp
    src/framework/http/http_server.cpp)
target_link_libraries(protorelay_http PUBLIC protorelay_framework)
protorelay_module(protorelay_h2
    src/framework/http/codec/h2_codec.cpp src/framework/http/h2/h2_framer.cpp
    src/framework/http/h2/h2_hpack.cpp src/framework/http/h2/h2_session_inst.cpp
    src/framework/http/h2/h2_server.cpp)
target_link_libraries(protorelay_h2 PUBLIC protorelay_http)

if(NOT PROTORELAY_BUILD_MAIL)
    set(COMMON_SRCS "")
    return()
endif()

protorelay_module(protorelay_storage
    src/framework/storage/distributed_file_storage_provider.cpp
    src/framework/storage/local_file_storage_provider.cpp
    src/framework/storage/local_file_write_stream.cpp
    src/framework/storage/local_storage_runtime.cpp)
if(ENABLE_HDFS_WEB_STORAGE)
    target_sources(protorelay_storage PRIVATE src/framework/storage/hdfs_web_storage_provider.cpp)
endif()
if(ENABLE_S3_STORAGE)
    target_sources(protorelay_storage PRIVATE src/framework/storage/s3_storage_provider.cpp)
endif()
if(ENABLE_HDFS_WEB_STORAGE OR ENABLE_S3_STORAGE)
    target_link_libraries(protorelay_storage PRIVATE CURL::libcurl)
endif()
if(ENABLE_S3_STORAGE)
    target_link_libraries(protorelay_storage PRIVATE OpenSSL::Crypto)
endif()

# Mail object layouts are application adapters, independent of DB and runtime.
protorelay_module(protorelay_mail_storage
    src/mail_system/back/storage/mail_object_key_layout.cpp
    src/mail_system/back/storage/routed_mail_body_provider.cpp
    src/mail_system/back/storage/routed_local_file_provider.cpp)
target_link_libraries(protorelay_mail_storage PUBLIC protorelay_storage PRIVATE OpenSSL::Crypto)
if(ENABLE_LOCAL_SEGMENT_STORAGE)
    target_compile_definitions(protorelay_mail_storage PUBLIC ENABLE_LOCAL_SEGMENT_STORAGE=1)
    target_sources(protorelay_mail_storage PRIVATE src/mail_system/back/storage/local_segment_provider.cpp)
    target_link_libraries(protorelay_mail_storage PRIVATE OpenSSL::Crypto Threads::Threads protorelay_logging)
endif()
if(ENABLE_S3_STORAGE)
    target_sources(protorelay_mail_storage PRIVATE
        src/mail_system/back/storage/s3_split_mail_provider.cpp
        src/mail_system/back/storage/s3_upload_batcher.cpp
        src/mail_system/back/storage/split_mail_format.cpp)
    target_link_libraries(protorelay_mail_storage PRIVATE OpenSSL::Crypto Threads::Threads)
endif()

protorelay_module(protorelay_db_mysql
    src/mail_system/back/db/mysql_pool.cpp src/mail_system/back/db/mysql_service.cpp
    src/mail_system/back/db/distributed_mysql_pool.cpp)
target_include_directories(protorelay_db_mysql SYSTEM PRIVATE ${MYSQL_INCLUDE_DIRS})
target_link_libraries(protorelay_db_mysql PRIVATE ${MYSQL_LIBRARIES})
if(HAVE_MARIADB)
    protorelay_module(protorelay_db_mariadb
        src/mail_system/back/db/mariadb_pool.cpp src/mail_system/back/db/mariadb_service.cpp)
    target_include_directories(protorelay_db_mariadb SYSTEM PRIVATE ${MARIADB_INCLUDE_DIR})
    target_link_libraries(protorelay_db_mariadb PRIVATE protorelay_readiness protorelay_db_mysql ${CMAKE_DL_LIBS})
endif()

# SQLite 可选驱动：本地文件库（轻量节点本地状态存储方向）。PRIVATE 链
# protorelay_db_mysql（SQLitePoolFactory 复用引擎无关的 MySQLPool），静态库
# 的 PRIVATE 依赖在 CMake 中仍会向消费者传播链接（与 MariaDB 模块同惯例）。
if(HAVE_SQLITE3)
    protorelay_module(protorelay_db_sqlite
        src/mail_system/back/db/sqlite_service.cpp src/mail_system/back/db/sqlite_pool.cpp)
    # FindSQLite3 的导入目标改名：CMake 4.3 起规范名是 SQLite3::SQLite3，
    # 旧名 SQLite::SQLite3 被标记 deprecated（<4.3 只有旧名，无 alias）。
    # 两者是同一目标，按 CMake 版本择一。
    if(TARGET SQLite3::SQLite3)
        set(PR_SQLITE_TARGET SQLite3::SQLite3)
    else()
        set(PR_SQLITE_TARGET SQLite::SQLite3)
    endif()
    target_link_libraries(protorelay_db_sqlite PRIVATE protorelay_db_mysql ${PR_SQLITE_TARGET})
endif()

protorelay_module(protorelay_smtp_client src/mail_system/back/smtp_client/client_session.cpp)
target_link_libraries(protorelay_smtp_client PUBLIC protorelay_runtime)

protorelay_module(protorelay_mail_core
    src/mail_system/back/cli/help_text.cpp src/mail_system/back/bootstrap.cpp
    src/mail_system/back/mailServer/mail_server_base.cpp
    src/mail_system/back/db/sql_queries.cpp src/mail_system/back/algorithm/snow.cpp
    src/mail_system/back/algorithm/smtp_utils.cpp src/mail_system/back/common/bcrypt.cpp
    src/mail_system/back/common/account_policy.cpp
    src/mail_system/back/common/account_authentication.cpp
    src/mail_system/back/repository/mailbox_repository.cpp
    src/mail_system/back/repository/imap_mutation_repository.cpp
    src/mail_system/back/repository/webmail_read_repository.cpp
    src/mail_system/back/repository/imap_message_repository.cpp
    src/mail_system/back/repository/imap_folder_repository.cpp
    src/mail_system/back/common/imap_append_service.cpp
    src/mail_system/back/repository/webmail_action_repository.cpp
    src/mail_system/back/repository/web_session_repository.cpp
    src/mail_system/back/repository/pop3_mailbox_repository.cpp
    src/mail_system/back/repository/pop3_lock_repository.cpp
    src/mail_system/back/repository/account_repository.cpp
    src/mail_system/back/repository/persistence_repository.cpp
    src/mail_system/back/repository/smtp_metadata_batch_repository.cpp
    src/mail_system/back/inbound/inbound_verifier.cpp
    src/mail_system/back/submission/mail_submission_service.cpp
    src/mail_system/back/persist_storage/persistent_queue.cpp
    src/mail_system/back/persist_storage/persist_submission.cpp
    src/mail_system/back/persist_storage/durable_publish_queue.cpp
    src/mail_system/back/persist_storage/inbound_durable_spool.cpp
    src/mail_system/back/repository/inbound_spool_recipients.cpp
    src/mail_system/back/router/table_shard_router.cpp
    src/mail_system/back/mailServer/outbound/outbox_repository.cpp
    src/mail_system/back/mailServer/outbound/outbound_utils.cpp
    src/mail_system/back/mailServer/outbound/mx_routing_utils.cpp
    src/mail_system/back/mailServer/outbound/cares_dns_resolver.cpp
    src/mail_system/back/mailServer/outbound/outbound_server.cpp
    src/mail_system/back/mailServer/outbound/outbound_smtp_session.cpp)
if(ENABLE_LOCAL_SEGMENT_STORAGE)
    target_sources(protorelay_mail_core PRIVATE
        src/mail_system/back/persist_storage/smtp_durable_spool.cpp
        src/mail_system/back/repository/smtp_spool_publication.cpp)
endif()
target_link_libraries(protorelay_mail_core PRIVATE OpenSSL::Crypto)
target_link_libraries(protorelay_mail_core PUBLIC
    protorelay_framework protorelay_runtime protorelay_mail_storage protorelay_smtp_client
    protorelay_db_mysql protorelay_native_net)
if(TARGET protorelay_native_tls)
    target_link_libraries(protorelay_mail_core PUBLIC protorelay_native_tls)
endif()
if(HAVE_SQLITE3)
    target_compile_definitions(protorelay_mail_core PRIVATE HAVE_SQLITE3=1)
    target_link_libraries(protorelay_mail_core PRIVATE protorelay_db_sqlite)
endif()
target_include_directories(protorelay_mail_core SYSTEM PRIVATE ${CARES_INCLUDE_DIRS} ${MYSQL_INCLUDE_DIRS})
if(CARES_LIBRARY_DIRS)
    target_link_directories(protorelay_mail_core PRIVATE ${CARES_LIBRARY_DIRS})
endif()
target_link_libraries(protorelay_mail_core PRIVATE ${CARES_LIBRARIES})
if(USE_SSL)
    target_link_libraries(protorelay_mail_core PUBLIC OpenSSL::SSL OpenSSL::Crypto)
endif()
if(HAVE_MARIADB)
    target_compile_definitions(protorelay_mail_core PRIVATE HAVE_MARIADB=1)
    target_link_libraries(protorelay_mail_core PRIVATE protorelay_db_mariadb)
endif()

protorelay_module(protorelay_mail_protocols
    src/mail_system/back/mailServer/fsm/imaps/imap_utils.cpp
    src/mail_system/back/mailServer/session/smtps_session_inst.cpp
    src/mail_system/back/mailServer/session/imaps_session_inst.cpp
    src/mail_system/back/mailServer/session/pop3_session_inst.cpp
    src/mail_system/back/mailServer/fsm/smtps/traditional_smtps_fsm_inst.cpp
    src/mail_system/back/mailServer/fsm/imaps/traditional_imaps_fsm_inst.cpp
    src/mail_system/back/mailServer/fsm/pop3/traditional_pop3_fsm_inst.cpp)
target_link_libraries(protorelay_mail_protocols PUBLIC protorelay_mail_core)
set(PROTORELAY_MAIL_TARGETS
    smtpsServer imapsServer mailServer pop3Server webmailServer webmail_test
    http_session_read_test persist_submission_test smtp_persist_ack_test
    mariadb_async_test session_base_test
    server_base_test outbound_utils_test starttls_handoff_test pipeline_deferred_test
    fsm_bench smtps_fsm_test smtps_fsm_concurrency_test imaps_fsm_test pop3_fsm_test
    pop3_timer_boundary_test watchdog_timeout_test watchdog_cross_thread_test h2_multistream_test outbound_smoke)
set(COMMON_SRCS "")
