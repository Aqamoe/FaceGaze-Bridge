# 每次构建前刷新 Git Tag 版本文件：只有版本号实际变化时才改写磁盘文件，
# 避免无谓的全量重编，同时保证打完新 tag 直接 build 即可生效。
add_custom_target(fgb_version_gen ALL
    COMMAND ${CMAKE_COMMAND}
        -DFGB_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFGB_OUTPUT_DIR=${CMAKE_BINARY_DIR}/generated
        -DFGB_VERSION_OVERRIDE=${FGB_VERSION_OVERRIDE}
        -P "${CMAKE_SOURCE_DIR}/cmake/GenVersion.cmake"
    VERBATIM)

add_library(fgb_base STATIC
    base/log.cpp
    base/log_gate.cpp
    base/log_rotate.cpp
    base/clock.cpp
    base/json.cpp
    base/json_value.cpp
    base/hash.cpp
    base/paths.cpp
    base/process_stats.cpp
    base/crash.cpp
    base/diagnostics.cpp
    "${CMAKE_BINARY_DIR}/generated/fgb_version.cpp")
add_dependencies(fgb_base fgb_version_gen)
target_include_directories(fgb_base PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(fgb_base PUBLIC fgb_options)
if(WIN32)
    # bcrypt 只给 base/hash.cpp（模块库校验下载包）
    target_link_libraries(fgb_base PRIVATE winmm psapi dbghelp bcrypt)
endif()

add_library(fgb_core STATIC
    core/model/shape.cpp
    core/model/frame.cpp
    core/model/gaze_profile.cpp)
target_link_libraries(fgb_core PUBLIC fgb_base)

add_library(fgb_osc STATIC
    osc/encoder.cpp
    osc/decoder.cpp)
target_link_libraries(fgb_osc PUBLIC fgb_base)

add_library(fgb_net STATIC
    net/udp_socket.cpp
    net/tcp_listener.cpp
    net/ws_codec.cpp
    net/ws_server.cpp
    net/proxy_config.cpp
    net/http_client.cpp
    net/update_check.cpp
    net/update_manager.cpp
    net/mdns.cpp)
target_link_libraries(fgb_net PUBLIC fgb_base PRIVATE fgb_config)
if(WIN32)
    # advapi32：更新管理器要读 HKCU 卸载项判断"是不是安装器装的副本"
    target_link_libraries(fgb_net PRIVATE ws2_32 winhttp advapi32)
endif()

# VRCFT 模块兼容层：协议编解码 + 数据转换 + 沙箱服务 + 进程管理 + 模块发现
add_library(fgb_vrcft STATIC
    vrcft/protocol.cpp
    vrcft/update_data.cpp
    vrcft/sandbox_server.cpp
    vrcft/module_host.cpp
    vrcft/module_registry.cpp
    vrcft/module_library.cpp
    vrcft/native_library.cpp)
target_link_libraries(fgb_vrcft PUBLIC fgb_core fgb_net fgb_config)
if(WIN32)
    target_link_libraries(fgb_vrcft PRIVATE bcrypt)
endif()

# 抓包文件格式。engine 与 params（校准推导要读抓包）都要用
add_library(fgb_capture STATIC
    capture/capture_file.cpp)
target_link_libraries(fgb_capture PUBLIC fgb_base)

# 参数派生层：把协议层的肌肉形状换算成 VRChat 认的 v2 参数，外加 v1 legacy、地址发现与校准
add_library(fgb_params STATIC
    params/catalog.cpp
    params/v2_params.cpp
    params/v1_params.cpp
    params/avatar_config.cpp
    params/oscquery.cpp
    params/preview_tap.cpp
    params/gaze_profile.cpp
    params/calibration.cpp)
target_link_libraries(fgb_params PUBLIC fgb_core fgb_base fgb_capture fgb_vrcft fgb_net)

# 配置与后处理
add_library(fgb_config STATIC
    config/ini.cpp
    config/outputs.cpp
    config/settings.cpp
    config/osc_map.cpp)
target_link_libraries(fgb_config PUBLIC fgb_base)

# SteamVR 启动项：只 vendor openvr.h，运行时从用户已安装的 SteamVR 目录
# 动态加载 openvr_api.dll（不产生再分发义务，见 ADR-0020）。
add_library(fgb_steamvr STATIC
    openvr/client_runtime.cpp
    openvr/driver_reg.cpp
    openvr/steamvr.cpp
    openvr/steamvr_watch.cpp
    openvr/overlay.cpp)
target_include_directories(fgb_steamvr PUBLIC "${CMAKE_SOURCE_DIR}/third_party")
target_link_libraries(fgb_steamvr PUBLIC fgb_base)
if(WIN32)
    target_link_libraries(fgb_steamvr PRIVATE advapi32)
endif()

add_library(fgb_process STATIC
    core/process/one_euro.cpp
    core/process/gaze_estimator.cpp
    core/process/gaze_normalizer.cpp
    core/process/gaze_calibrator.cpp
    core/process/gaze_stabilizer.cpp
    gaze_calib/plan.cpp
    gaze_calib/collector.cpp
    gaze_calib/fit.cpp)
target_link_libraries(fgb_process PUBLIC fgb_core)

# VRSS 组件的公共部分：几何解析与输出换算。provider 进程控制/驱动探测在后续文件里。
# 不依赖 engine，避免 engine -> vrss -> engine 的环。
add_library(fgb_vrss STATIC
    vrss/geometry.cpp
    vrss/geometry_feed.cpp
    vrss/identity.cpp
    vrss/paths.cpp
    vrss/runtime.cpp
    vrss/workflow.cpp)
target_link_libraries(fgb_vrss PUBLIC fgb_core fgb_config PRIVATE fgb_steamvr)
if(WIN32)
    # user32: 持久身份写入后广播 WM_SETTINGCHANGE（SendMessageTimeoutW）
    target_link_libraries(fgb_vrss PRIVATE shell32 advapi32 ws2_32 user32)
endif()

# VMC 协议的共享部分（blendshape 名字表）：输入和输出都用它，
# 各自维护一份就会出现"能收不能发"。
add_library(fgb_vmc STATIC
    vmc/vmc_map.cpp)
target_link_libraries(fgb_vmc PUBLIC fgb_core)

add_library(fgb_engine STATIC
    engine/source_merger.cpp
    sinks/vrchat_sink.cpp
    sinks/vrchat_face.cpp
    sinks/vmc_sink.cpp
    sinks/shm_sink.cpp
    sinks/udp_binary_sink.cpp
    sinks/capture_sink.cpp
    sinks/openvr_gaze_sink.cpp
    sinks/vrss_gaze_sink.cpp
    sinks/ws_json_sink.cpp
    sources/vmc_source.cpp
    sources/osc_target.cpp
    sources/osc_source.cpp
    sources/livelink_source.cpp
    sources/vrcft_source.cpp
    sources/native_source.cpp
    sources/native_host_source.cpp
    sources/replay_source.cpp
    engine/engine.cpp)
target_link_libraries(fgb_engine PUBLIC fgb_core fgb_osc fgb_net fgb_vrcft fgb_params fgb_capture
                                      fgb_config fgb_process fgb_vmc fgb_vrss fgb_steamvr)
target_include_directories(fgb_engine PUBLIC "${CMAKE_SOURCE_DIR}/sdk")

# 控制面：WebSocket IPC + 本地静态页面
add_library(fgb_web STATIC
    web/ipc.cpp
    web/ipc_telemetry.cpp
    web/ipc_calibration.cpp
    web/ipc_modules.cpp
    web/ipc_http.cpp
    gaze_calib/session.cpp
    gaze_calib/probe.cpp)
target_link_libraries(fgb_web PUBLIC fgb_engine fgb_net fgb_process fgb_steamvr)
if(WIN32)
    target_link_libraries(fgb_web PRIVATE ole32 comdlg32 shell32)
endif()

# 版本信息 + 图标：各 exe 共用一份模板，内部名/原始文件名/说明各自填。
# 图标只给产品入口：fgb-cli 长得和界面入口一样，用户会双击错程序。
function(fgb_add_windows_resources target internal_name original_filename description)
    if(NOT WIN32)
        return()
    endif()
    cmake_parse_arguments(ARG "NO_ICON" "" "" ${ARGN})
    set(FGB_RC_ICON_LINE "")
    if(NOT ARG_NO_ICON)
        set(FGB_RC_ICON_LINE
            "101 ICON \"${CMAKE_SOURCE_DIR}/packaging/icon.ico\"")
    endif()
    set(FGB_RC_INTERNAL_NAME "${internal_name}")
    set(FGB_RC_FILENAME "${original_filename}")
    set(FGB_RC_DESCRIPTION "${description}")
    configure_file("${CMAKE_SOURCE_DIR}/packaging/app.rc.in"
                   "${CMAKE_CURRENT_BINARY_DIR}/res/${target}.rc" @ONLY)
    target_sources(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/res/${target}.rc")
    target_include_directories(${target} PRIVATE "${CMAKE_BINARY_DIR}/generated")
    add_dependencies(${target} fgb_version_gen)
endfunction()

# 跨进程原生模块宿主：每个模块一个进程，崩溃不带走引擎（ADR-0032）
add_executable(fgb-host-native native_host/host_main.cpp)
target_link_libraries(fgb-host-native PRIVATE fgb_engine)
set_target_properties(fgb-host-native PROPERTIES OUTPUT_NAME "fgb-host-native")
if(WIN32)
    target_compile_definitions(fgb-host-native PRIVATE UNICODE _UNICODE)
endif()
fgb_add_windows_resources(fgb-host-native "fgb-host-native" "fgb-host-native.exe"
    "FaceGaze Bridge Native Module Host" NO_ICON)

if(FGB_BUILD_CLI)
    add_executable(fgb-cli cli/main.cpp)
    target_link_libraries(fgb-cli PRIVATE fgb_engine fgb_web)
    set_target_properties(fgb-cli PROPERTIES OUTPUT_NAME "fgb-cli")
    fgb_add_windows_resources(fgb-cli "fgb-cli" "fgb-cli.exe"
        "FaceGaze Bridge Engine (command line)" NO_ICON)

    # 页面资源随可执行文件走：fgb-cli 是发页面的那一侧，fgb-ui 只是外壳
    add_custom_command(TARGET fgb-cli POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/ui" "$<TARGET_FILE_DIR:fgb-cli>/ui"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/packaging/app.vrmanifest"
                "$<TARGET_FILE_DIR:fgb-cli>/app.vrmanifest"
        COMMENT "复制 UI 资源与 SteamVR manifest → $<TARGET_FILE_DIR:fgb-cli>")
endif()

# 产品入口：FaceGaze Bridge.exe（WebView2 外壳，同时负责把引擎拉起来）。
# sdk 缺失（离线/下载失败）时只跳过这一个目标，不影响引擎
option(FGB_BUILD_UI "Build the FaceGaze Bridge window shell (WebView2)" ON)
if(WIN32 AND FGB_BUILD_UI)
    include(${CMAKE_SOURCE_DIR}/cmake/WebView2.cmake)
    fgb_webview2_target(FGB_WEBVIEW2_TARGET)
    if(FGB_WEBVIEW2_TARGET)
        add_executable(fgb-ui WIN32 ui/main.cpp)
        target_link_libraries(fgb-ui PRIVATE ${FGB_WEBVIEW2_TARGET} fgb_options fgb_base ws2_32)
        # 用户双击的那个文件就叫产品名；命令行/探针里仍可按 fgb-ui 目标名引用
        set_target_properties(fgb-ui PROPERTIES OUTPUT_NAME "FaceGaze Bridge")
        fgb_add_windows_resources(fgb-ui "fgb-ui" "FaceGaze Bridge.exe" "FaceGaze Bridge")
    endif()
endif()

# 原生 C ABI 示例模块（无硬件也能验证整条链路）
option(FGB_BUILD_SAMPLE_MODULE "Build the native C ABI sample modules" ON)
if(WIN32 AND FGB_BUILD_SAMPLE_MODULE)
    function(fgb_add_sample_module target source output_name)
        add_library(${target} MODULE "${source}")
        target_link_libraries(${target} PRIVATE fgb_options)
        target_include_directories(${target} PRIVATE "${CMAKE_SOURCE_DIR}/sdk")
        set_target_properties(${target} PROPERTIES
            PREFIX ""
            OUTPUT_NAME "${output_name}"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
    endfunction()

    # native-sine 保留为 v1 兼容性基准（旧模块不写 gaze 字段）
    fgb_add_sample_module(fgb-sample-native
        "${CMAKE_SOURCE_DIR}/sdk/samples/native-sine/native_sine.cpp" "fgb-sample-native")
    # ADR-0030 验证用：面捕与独立注视各一个模块
    fgb_add_sample_module(fgb-sample-face
        "${CMAKE_SOURCE_DIR}/sdk/samples/native-face/native_face.cpp" "fgb-sample-face")
    fgb_add_sample_module(fgb-sample-gaze
        "${CMAKE_SOURCE_DIR}/sdk/samples/native-gaze/native_gaze.cpp" "fgb-sample-gaze")
    # ABI v2 属性掩码：只给 openness/pupil，不给 gaze
    fgb_add_sample_module(fgb-sample-openness
        "${CMAKE_SOURCE_DIR}/sdk/samples/native-openness/native_openness.cpp"
        "fgb-sample-openness")
endif()

# 可选组件：NVIDIA VRSS 可变速率超采样（注视点抗锯齿）的驱动级 provider。
# 独立 exe，不链接进 fgb-cli：它需要管理员令牌、调用未文档化的 NVAPI 私有表。
option(FGB_BUILD_VRSS "Build the optional NVIDIA VRSS provider" ON)
if(WIN32 AND FGB_BUILD_VRSS)
    set(FGB_VRSS_ROOT "${CMAKE_SOURCE_DIR}/third_party/vrss")
    add_executable(fgb-vrss-provider "${FGB_VRSS_ROOT}/provider/provider.cpp")
    target_include_directories(fgb-vrss-provider PRIVATE
        "${FGB_VRSS_ROOT}/provider" "${FGB_VRSS_ROOT}/nvapi")
    target_compile_features(fgb-vrss-provider PRIVATE cxx_std_17)
    target_compile_options(fgb-vrss-provider PRIVATE /utf-8 /EHsc /W3)
    target_compile_definitions(fgb-vrss-provider PRIVATE
        UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
    set_target_properties(fgb-vrss-provider PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        OUTPUT_NAME "fgb-vrss-provider")
    target_link_directories(fgb-vrss-provider PRIVATE "${FGB_VRSS_ROOT}/nvapi/amd64")
    target_link_libraries(fgb-vrss-provider PRIVATE
        "${FGB_VRSS_ROOT}/nvapi/amd64/nvapi64.lib"
        "${FGB_VRSS_ROOT}/openvr/openvr_api.lib"
        psapi version)
    add_custom_command(TARGET fgb-vrss-provider POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${FGB_VRSS_ROOT}/openvr/openvr_api.dll"
                "$<TARGET_FILE_DIR:fgb-vrss-provider>/openvr_api.dll"
        COMMENT "复制 openvr_api.dll 到 VRSS provider 旁")

    add_executable(fgb-export-geometry "${FGB_VRSS_ROOT}/provider/export_openvr_geometry.cpp")
    target_include_directories(fgb-export-geometry PRIVATE "${FGB_VRSS_ROOT}/provider")
    target_compile_features(fgb-export-geometry PRIVATE cxx_std_17)
    target_compile_options(fgb-export-geometry PRIVATE /utf-8 /EHsc /W3)
    target_compile_definitions(fgb-export-geometry PRIVATE
        UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
    set_target_properties(fgb-export-geometry PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        OUTPUT_NAME "fgb-export-geometry")
    target_link_libraries(fgb-export-geometry PRIVATE
        "${FGB_VRSS_ROOT}/openvr/openvr_api.lib")
    add_custom_command(TARGET fgb-export-geometry POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${FGB_VRSS_ROOT}/openvr/openvr_api.dll"
                "$<TARGET_FILE_DIR:fgb-export-geometry>/openvr_api.dll"
        COMMENT "复制 openvr_api.dll 到几何导出器旁")

    # 开发构建也要能直接跑：把 runtime/vrss 放在 fgb-cli 旁，和 dist 的布局一致。
    add_custom_target(fgb-vrss-runtime ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:fgb-vrss-provider>/runtime/vrss"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:fgb-vrss-provider>"
                "$<TARGET_FILE_DIR:fgb-vrss-provider>/runtime/vrss/fgb-vrss-provider.exe"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:fgb-export-geometry>"
                "$<TARGET_FILE_DIR:fgb-vrss-provider>/runtime/vrss/fgb-export-geometry.exe"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${FGB_VRSS_ROOT}/openvr/openvr_api.dll"
                "$<TARGET_FILE_DIR:fgb-vrss-provider>/runtime/vrss/openvr_api.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${FGB_VRSS_ROOT}/provider/calibration-default.txt"
                "$<TARGET_FILE_DIR:fgb-vrss-provider>/runtime/vrss/calibration.txt"
        DEPENDS fgb-vrss-provider fgb-export-geometry)

    install(TARGETS fgb-vrss-provider fgb-export-geometry RUNTIME DESTINATION runtime/vrss)
    install(FILES "${FGB_VRSS_ROOT}/openvr/openvr_api.dll" DESTINATION runtime/vrss)
    install(FILES "${FGB_VRSS_ROOT}/provider/calibration-default.txt"
            DESTINATION runtime/vrss RENAME calibration.txt)
    install(FILES "${FGB_VRSS_ROOT}/LICENSE" DESTINATION licenses RENAME vrss-tuner-LICENSE.txt)
    install(FILES "${FGB_VRSS_ROOT}/openvr/LICENSE" DESTINATION licenses RENAME vrss-openvr-LICENSE.txt)
    install(FILES "${FGB_VRSS_ROOT}/nvapi/License.txt" DESTINATION licenses RENAME vrss-nvapi-LICENSE.txt)
    install(FILES "${FGB_VRSS_ROOT}/PATCHES.md" DESTINATION runtime/vrss)
endif()

# 可选 SteamVR 眼追注入驱动（默认关闭，用户开启 OpenVR 注视输出后按需注册到 SteamVR）。
if(WIN32)
    add_library(fgb-openvr-driver MODULE openvr/driver/driver_fgb_eye.cpp)
    target_include_directories(fgb-openvr-driver PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/third_party")
    target_link_libraries(fgb-openvr-driver PRIVATE fgb_options)
    set_target_properties(fgb-openvr-driver PROPERTIES
        PREFIX ""
        OUTPUT_NAME "driver_fgb_eye"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

    add_custom_target(fgb-openvr-runtime ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:fgb-openvr-driver>/runtime/openvr-driver/bin/win64"
        COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:fgb-openvr-driver>/runtime/openvr-driver/resources/settings"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:fgb-openvr-driver>"
                "$<TARGET_FILE_DIR:fgb-openvr-driver>/runtime/openvr-driver/bin/win64/driver_fgb_eye.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/openvr/driver/driver.vrdrivermanifest"
                "$<TARGET_FILE_DIR:fgb-openvr-driver>/runtime/openvr-driver/driver.vrdrivermanifest"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/openvr/driver/default.vrsettings"
                "$<TARGET_FILE_DIR:fgb-openvr-driver>/runtime/openvr-driver/resources/settings/default.vrsettings"
        DEPENDS fgb-openvr-driver)

    install(TARGETS fgb-openvr-driver
        RUNTIME DESTINATION runtime/openvr-driver/bin/win64
        LIBRARY DESTINATION runtime/openvr-driver/bin/win64)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/openvr/driver/driver.vrdrivermanifest"
        DESTINATION runtime/openvr-driver)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/openvr/driver/default.vrsettings"
        DESTINATION runtime/openvr-driver/resources/settings)
endif()

# ---- 发布包：用户双击就能跑 ----
#
#   cmake --install build/release --config Release --prefix dist
#
# 目录布局（见 AGENT.md §3.3）：exe 平铺在根，页面在 ui/。
# 唯一入口是「FaceGaze Bridge.exe」——它会自己拉起 fgb-cli，不再需要 .cmd。
if(WIN32)
    if(TARGET fgb-cli)
        install(TARGETS fgb-cli RUNTIME DESTINATION .)
    endif()
    if(TARGET fgb-host-native)
        install(TARGETS fgb-host-native RUNTIME DESTINATION .)
    endif()
    if(TARGET fgb-ui)
        # 静态链接 WebView2Loader，所以 exe 旁边不需要任何 DLL
        install(TARGETS fgb-ui RUNTIME DESTINATION .)
    endif()
    install(DIRECTORY "${CMAKE_SOURCE_DIR}/ui/" DESTINATION ui)
    # SDK 整目录发布：头文件、文档、示例的源码布局与仓库 sdk/ 完全一致，
    # 模块开发者可以直接把 dist/sdk 或仓库 sdk/ 交给 CMake。
    install(DIRECTORY "${CMAKE_SOURCE_DIR}/sdk/" DESTINATION sdk)
    install(FILES
        "${CMAKE_SOURCE_DIR}/LICENSE"
        "${CMAKE_SOURCE_DIR}/NOTICE"
        DESTINATION sdk)
    if(TARGET fgb-sample-native)
        install(TARGETS fgb-sample-native
            RUNTIME DESTINATION sdk/samples/native-sine
            LIBRARY DESTINATION sdk/samples/native-sine)
    endif()
    if(TARGET fgb-sample-face)
        install(TARGETS fgb-sample-face
            RUNTIME DESTINATION sdk/samples/native-face
            LIBRARY DESTINATION sdk/samples/native-face)
    endif()
    if(TARGET fgb-sample-gaze)
        install(TARGETS fgb-sample-gaze
            RUNTIME DESTINATION sdk/samples/native-gaze
            LIBRARY DESTINATION sdk/samples/native-gaze)
    endif()
    if(TARGET fgb-sample-openness)
        install(TARGETS fgb-sample-openness
            RUNTIME DESTINATION sdk/samples/native-openness
            LIBRARY DESTINATION sdk/samples/native-openness)
    endif()
    install(FILES "${CMAKE_SOURCE_DIR}/packaging/README.txt" DESTINATION .)
    install(FILES
        "${CMAKE_SOURCE_DIR}/packaging/app.vrmanifest"
        "${CMAKE_SOURCE_DIR}/NOTICE"
        "${CMAKE_SOURCE_DIR}/LICENSE"
        DESTINATION .)
    install(FILES "${CMAKE_SOURCE_DIR}/third_party/openvr/LICENSE"
        DESTINATION licenses RENAME openvr-LICENSE.txt)
    install(FILES "${CMAKE_SOURCE_DIR}/third_party/dotnet/LICENSE.txt"
        DESTINATION licenses RENAME dotnet-LICENSE.txt)
    if(FGB_WEBVIEW2_SDK_DIR AND EXISTS "${FGB_WEBVIEW2_SDK_DIR}/LICENSE.txt")
        install(FILES "${FGB_WEBVIEW2_SDK_DIR}/LICENSE.txt"
            DESTINATION licenses RENAME webview2-LICENSE.txt)
    endif()
    if(FGB_WEBVIEW2_SDK_DIR AND EXISTS "${FGB_WEBVIEW2_SDK_DIR}/NOTICE.txt")
        install(FILES "${FGB_WEBVIEW2_SDK_DIR}/NOTICE.txt"
            DESTINATION licenses RENAME webview2-NOTICE.txt)
    endif()
endif()
