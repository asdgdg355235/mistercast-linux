cmake_minimum_required(VERSION 3.24)

project(mistercast VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
find_package(Qt6 6.5 REQUIRED COMPONENTS Core Widgets DBus Network)

if(BUILD_TESTING)
    add_executable(crt_modeline_test tests/CrtModelineTest.cpp src/ui/CrtModeControls.cpp)
    set_target_properties(crt_modeline_test PROPERTIES AUTOMOC ON)
    target_compile_definitions(crt_modeline_test PRIVATE MISTERCAST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(crt_modeline_test PRIVATE mistercast_core Qt6::Test Qt6::Widgets)
    target_compile_options(crt_modeline_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME crt_modeline COMMAND crt_modeline_test)
    set_tests_properties(crt_modeline PROPERTIES TIMEOUT 10 LABELS unit ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    add_executable(crt_stream_test tests/CrtStreamTest.cpp
        src/stream/StreamController.cpp src/stream/StreamSession.cpp src/audio/PipeWireAudioCapture.cpp)
    set_target_properties(crt_stream_test PROPERTIES AUTOMOC ON)
    target_link_libraries(crt_stream_test PRIVATE mistercast_core Qt6::Test PkgConfig::PIPEWIRE PkgConfig::LZ4)
    target_compile_options(crt_stream_test PRIVATE -Wall -Wextra -Wpedantic)
    target_link_options(crt_stream_test PRIVATE
        -Wl,--wrap=send -Wl,--wrap=sendto -Wl,--wrap=if_nametoindex)
    add_test(NAME crt_stream COMMAND crt_stream_test)
    set_tests_properties(crt_stream PROPERTIES TIMEOUT 10 LABELS integration RESOURCE_LOCK "groovy_udp_32100;groovy_udp_32101")

    find_package(Qt6 6.5 REQUIRED COMPONENTS Test)
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3 libspa-0.2)
pkg_check_modules(LZ4 REQUIRED IMPORTED_TARGET liblz4)
pkg_check_modules(LCMS2 REQUIRED IMPORTED_TARGET lcms2)

add_library(switchres_calculator STATIC
    third_party/switchres/modeline.cpp
    third_party/switchres/monitor.cpp
    third_party/switchres/log.cpp
)
target_include_directories(switchres_calculator SYSTEM PUBLIC third_party/switchres)
set_target_properties(switchres_calculator PROPERTIES CXX_EXTENSIONS ON POSITION_INDEPENDENT_CODE ON)

add_library(mistercast_core
    src/input/Ps2Input.cpp
    src/input/Ps2Input.h
    src/input/ControllerMapping.h
    src/input/VirtualGamepad.cpp
    src/input/VirtualGamepad.h
    src/input/ControllerInput.cpp
    src/input/ControllerInput.h
    src/input/ControllerReceiver.cpp
    src/input/ControllerReceiver.h
    src/input/MpvIpc.cpp
    src/input/MpvIpc.h
    src/net/UdpSocket.cpp
    src/net/UdpSocket.h
    src/core/AudioFrameCadence.h
    src/core/CrtGeometry.cpp
    src/core/CrtGeometry.h
    src/core/Gamma24Tables.h
    src/core/CrtModeline.cpp
    src/core/CrtModeline.h
    src/core/FrameFields.cpp
    src/core/FrameFields.h
    src/core/Modeline.h
    src/core/ModelineCatalog.cpp
    src/core/ModelineCatalog.h
    src/core/IccTransform.cpp
    src/core/IccTransform.h
    src/core/FrameMailbox.cpp
    src/core/FrameMailbox.h
    src/core/FrameProcessor.cpp
    src/core/FrameProcessor.h
    src/core/Scaler.cpp
    src/core/Scaler.h
    src/core/ScalingExecutor.cpp
    src/core/ScalingExecutor.h
    src/core/LancIRRuntime.h
    src/core/FrameSequence.h
    src/core/StreamTypes.h
    src/core/StereoSampleRing.cpp
    src/core/StereoSampleRing.h
    src/stream/GroovyMister.cpp
    src/stream/GroovyMister.h
    src/stream/GroovyVideoEncoder.cpp
    src/stream/GroovyVideoEncoder.h
    src/stream/GroovyProtocolCodec.cpp
    src/stream/GroovyProtocolCodec.h
    src/stream/StreamTimingPolicy.cpp
    src/stream/StreamTimingPolicy.h
)

target_include_directories(mistercast_core PUBLIC src)
target_include_directories(mistercast_core SYSTEM PRIVATE third_party/avir)
target_link_libraries(mistercast_core PRIVATE PkgConfig::LZ4 PkgConfig::LCMS2 switchres_calculator PUBLIC Threads::Threads)
target_compile_options(mistercast_core PRIVATE -Wall -Wextra -Wpedantic)

add_library(mistercast_gui STATIC
    src/app/CrtGeometryProfile.cpp
    src/app/CrtGeometryProfile.h
    src/ui/CrtGeometryControls.cpp
    src/ui/CrtGeometryControls.h
    src/app/StreamingCoordinator.cpp
    src/app/StreamingCoordinator.h
    src/audio/PipeWireAudioCapture.cpp
    src/audio/PipeWireAudioCapture.h
    src/capture/PipeWireVideoCapture.cpp
    src/capture/PipeWireVideoCapture.h
    src/capture/PortalRequest.cpp
    src/capture/PortalRequest.h
    src/capture/PortalResponse.cpp
    src/capture/PortalResponse.h
    src/capture/PortalSession.cpp
    src/capture/PortalSession.h
    src/capture/ScreenCastPortal.cpp
    src/capture/ScreenCastPortal.h
    src/stream/StreamConfig.h
    src/stream/StreamController.cpp
    src/stream/StreamController.h
    src/stream/StreamDiagnostics.h
    src/stream/StreamSession.cpp
    src/stream/StreamSession.h
    src/ui/IccProfileControls.cpp
    src/ui/IccProfileControls.h
    src/ui/MainWindow.cpp
    src/ui/MainWindow.h
    src/ui/CrtModeControls.cpp
    src/ui/CrtModeControls.h
    src/ui/ScalingSelector.cpp
    src/ui/ScalingSelector.h
)

set_target_properties(mistercast_gui PROPERTIES AUTOMOC ON)

target_link_libraries(mistercast_gui PUBLIC
    mistercast_core
    Qt6::Core
    Qt6::Widgets
    Qt6::DBus
    PkgConfig::PIPEWIRE
    PRIVATE Qt6::Network
)

target_compile_options(mistercast_gui PRIVATE -Wall -Wextra -Wpedantic)
add_executable(mistercast src/main.cpp)
target_link_libraries(mistercast PRIVATE mistercast_gui)
target_compile_options(mistercast PRIVATE -Wall -Wextra -Wpedantic)

qt_add_resources(mistercast "modelines"
    PREFIX "/mistercast"
    FILES resources/modelines.dat
)

if(BUILD_TESTING)
    add_executable(main_window_test tests/MainWindowTest.cpp)
    set_target_properties(main_window_test PROPERTIES AUTOMOC ON)
    target_link_libraries(main_window_test PRIVATE mistercast_gui Qt6::Test Qt6::Network)
    qt_add_resources(main_window_test "modelines" PREFIX "/mistercast" FILES resources/modelines.dat)
    add_test(NAME main_window COMMAND main_window_test)
    set_tests_properties(main_window PROPERTIES LABELS integration TIMEOUT 15
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    add_test(NAME main_window_scaled COMMAND main_window_test)
    set_tests_properties(main_window_scaled PROPERTIES LABELS integration TIMEOUT 15
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=1.25")

    add_executable(icc_transform_test tests/IccTransformTest.cpp)
    set_target_properties(icc_transform_test PROPERTIES AUTOMOC ON)
    target_link_libraries(icc_transform_test PRIVATE mistercast_core Qt6::Test PkgConfig::LCMS2)
    target_compile_options(icc_transform_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME icc_transform COMMAND icc_transform_test profileErrors matrixAndLut bakedCalibration)
    set_tests_properties(icc_transform PROPERTIES LABELS unit TIMEOUT 15)

    add_executable(icc_profile_controls_test tests/IccProfileControlsTest.cpp src/ui/IccProfileControls.cpp)
    set_target_properties(icc_profile_controls_test PROPERTIES AUTOMOC ON)
    target_link_libraries(icc_profile_controls_test PRIVATE mistercast_core Qt6::Widgets Qt6::Test PkgConfig::LCMS2)
    target_compile_options(icc_profile_controls_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME icc_profile_controls COMMAND icc_profile_controls_test)
    set_tests_properties(icc_profile_controls PROPERTIES LABELS "integration;concurrency" TIMEOUT 15
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    set(MISTERCAST_ICC_TEST_PROFILE "" CACHE FILEPATH "Optional external ICC display profile test fixture")
    if(MISTERCAST_ICC_TEST_PROFILE)
        add_test(NAME icc_external_profile COMMAND icc_transform_test suppliedProfile)
        set_tests_properties(icc_external_profile PROPERTIES LABELS integration TIMEOUT 15
            ENVIRONMENT "MISTERCAST_ICC_TEST_PROFILE=${MISTERCAST_ICC_TEST_PROFILE}")
    endif()

    add_executable(pipewire_geometry_test tests/PipeWireGeometryTest.cpp
        src/capture/PipeWireVideoCapture.cpp src/capture/PipeWireVideoCapture.h)
    set_target_properties(pipewire_geometry_test PROPERTIES AUTOMOC ON)
    target_link_libraries(pipewire_geometry_test PRIVATE mistercast_core Qt6::Test
        PkgConfig::PIPEWIRE PkgConfig::LCMS2 PkgConfig::LZ4)
    target_compile_options(pipewire_geometry_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME pipewire_geometry COMMAND pipewire_geometry_test)
    set_tests_properties(pipewire_geometry PROPERTIES LABELS "integration;concurrency" TIMEOUT 15)

    add_executable(crt_geometry_controls_test tests/CrtGeometryControlsTest.cpp
        src/app/CrtGeometryProfile.cpp src/ui/CrtGeometryControls.cpp src/ui/CrtGeometryControls.h)
    set_target_properties(crt_geometry_controls_test PROPERTIES AUTOMOC ON)
    target_link_libraries(crt_geometry_controls_test PRIVATE mistercast_core Qt6::Test Qt6::Widgets)
    target_compile_options(crt_geometry_controls_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME crt_geometry_controls COMMAND crt_geometry_controls_test)
    set_tests_properties(crt_geometry_controls PROPERTIES LABELS unit ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    add_executable(crt_geometry_test tests/CrtGeometryTest.cpp)
    target_link_libraries(crt_geometry_test PRIVATE mistercast_core)
    target_link_options(crt_geometry_test PRIVATE
        -Wl,--wrap=_Znwm -Wl,--wrap=_Znam -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc)
    target_compile_options(crt_geometry_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME crt_geometry COMMAND crt_geometry_test)
    set_tests_properties(crt_geometry PROPERTIES LABELS "unit;concurrency")

    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_executable(network_adapter_probe tests/NetworkAdapterProbe.cpp)
        target_link_libraries(network_adapter_probe PRIVATE mistercast_core)
        target_compile_options(network_adapter_probe PRIVATE -Wall -Wextra -Wpedantic)
        foreach(scenario IN ITEMS routing firewall)
            add_test(NAME network_adapter_${scenario} COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/network_adapter_namespace.py
                $<TARGET_FILE:network_adapter_probe> $<TARGET_FILE:main_window_test> ${scenario})
            set_tests_properties(network_adapter_${scenario} PROPERTIES
                LABELS integration SKIP_RETURN_CODE 77 TIMEOUT 30)
        endforeach()

        add_executable(gamma24_reference_test tests/Gamma24Reference.cpp)
        target_link_libraries(gamma24_reference_test PRIVATE mistercast_core)
        target_compile_options(gamma24_reference_test PRIVATE -Wall -Wextra -Wpedantic)
        add_test(NAME gamma24_oracle COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/reference/generate_gamma24.py
            --oracle ${CMAKE_CURRENT_BINARY_DIR}/gamma24-oracle.bin)
        set_tests_properties(gamma24_oracle PROPERTIES FIXTURES_SETUP gamma24_vectors LABELS unit TIMEOUT 90)
        add_test(NAME gamma24_exhaustive COMMAND gamma24_reference_test
            ${CMAKE_CURRENT_BINARY_DIR}/gamma24-oracle.bin)
        set_tests_properties(gamma24_exhaustive PROPERTIES FIXTURES_REQUIRED gamma24_vectors LABELS unit TIMEOUT 90)
    endif()

    set(MISTERCAST_CRT_ADJUST_SOURCE "" CACHE PATH "Pinned MiSTer-CRT-Adjust source for RTL tests")
    if(MISTERCAST_CRT_ADJUST_SOURCE)
        find_program(IVERILOG_EXECUTABLE iverilog REQUIRED)
        find_program(VVP_EXECUTABLE vvp REQUIRED)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME crt_geometry_rtl COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/rtl/check_reference.py
            ${MISTERCAST_CRT_ADJUST_SOURCE} ${IVERILOG_EXECUTABLE} ${VVP_EXECUTABLE}
            $<TARGET_FILE:crt_geometry_test>)
        set_tests_properties(crt_geometry_rtl PROPERTIES LABELS integration TIMEOUT 300)
    endif()

    add_executable(ps2_input_test tests/Ps2InputTest.cpp)
    target_link_libraries(ps2_input_test PRIVATE mistercast_core)
    target_compile_options(ps2_input_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME ps2_input COMMAND ps2_input_test)
    set_tests_properties(ps2_input PROPERTIES TIMEOUT 10 LABELS unit)

    add_executable(real_gamepad_test tests/RealGamepadTest.cpp)
    target_link_libraries(real_gamepad_test PRIVATE mistercast_core ${CMAKE_DL_LIBS})
    target_compile_options(real_gamepad_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME real_gamepad COMMAND real_gamepad_test)
    add_test(NAME sdl_gamepad_mapping COMMAND real_gamepad_test --sdl-mapping-only)
    set_tests_properties(sdl_gamepad_mapping PROPERTIES TIMEOUT 10 LABELS integration)
    set_tests_properties(real_gamepad PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77 LABELS "hardware;integration")
    add_executable(virtual_gamepad_test tests/VirtualGamepadTest.cpp)
    target_link_libraries(virtual_gamepad_test PRIVATE mistercast_core)
    target_link_options(virtual_gamepad_test PRIVATE -Wl,--wrap=open -Wl,--wrap=close -Wl,--wrap=write -Wl,--wrap=ioctl -Wl,--wrap=recvfrom)
    target_compile_options(virtual_gamepad_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME virtual_gamepad COMMAND virtual_gamepad_test)
    set_tests_properties(virtual_gamepad PROPERTIES TIMEOUT 15 LABELS "unit;integration")
    add_executable(scaling_executor_test tests/ScalingExecutorTest.cpp tests/LancIRReference.cpp)
    target_link_libraries(scaling_executor_test PRIVATE mistercast_core)
    target_include_directories(scaling_executor_test SYSTEM PRIVATE third_party/avir)
    target_compile_options(scaling_executor_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME scaling_executor COMMAND scaling_executor_test)
    set_tests_properties(scaling_executor PROPERTIES TIMEOUT 60 LABELS "unit;concurrency")

    add_executable(controller_input_test tests/ControllerInputTest.cpp)
    target_link_libraries(controller_input_test PRIVATE mistercast_core)
    target_compile_options(controller_input_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME controller_input COMMAND controller_input_test)
    set_tests_properties(controller_input PROPERTIES TIMEOUT 15 LABELS "unit;integration")

    add_executable(scaler_test tests/ScalerTest.cpp src/ui/ScalingSelector.cpp)
    set_target_properties(scaler_test PROPERTIES AUTOMOC ON)
    target_link_libraries(scaler_test PRIVATE mistercast_core Qt6::Test Qt6::Widgets)
    target_compile_options(scaler_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME scaler COMMAND scaler_test)
    set_tests_properties(scaler PROPERTIES TIMEOUT 10 LABELS unit ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    add_executable(frame_processor_test tests/FrameProcessorTest.cpp)
    set_target_properties(frame_processor_test PROPERTIES AUTOMOC ON)
    target_link_libraries(frame_processor_test PRIVATE mistercast_core Qt6::Test)
    target_compile_definitions(frame_processor_test PRIVATE
        MISTERCAST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(frame_processor_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME frame_processor COMMAND frame_processor_test)
    set_tests_properties(frame_processor PROPERTIES TIMEOUT 10 LABELS unit)

    add_executable(groovy_mister_test tests/GroovyMisterTest.cpp)
    set_target_properties(groovy_mister_test PROPERTIES AUTOMOC ON)
    target_link_libraries(groovy_mister_test PRIVATE mistercast_core Qt6::Test PkgConfig::LZ4)
    target_link_options(groovy_mister_test PRIVATE
        -Wl,--wrap=sendmmsg -Wl,--wrap=send -Wl,--wrap=ioctl)
    target_compile_options(groovy_mister_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME groovy_mister COMMAND groovy_mister_test)
    set_tests_properties(groovy_mister PROPERTIES TIMEOUT 10 LABELS integration)

    add_executable(concurrency_test tests/ConcurrencyTest.cpp)
    target_link_libraries(concurrency_test PRIVATE mistercast_core)
    target_compile_options(concurrency_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME concurrency COMMAND concurrency_test)
    set_tests_properties(concurrency PROPERTIES TIMEOUT 15 LABELS "unit;concurrency")

    add_executable(portal_response_test
        src/capture/PortalResponse.cpp
        tests/PortalResponseTest.cpp
    )
    set_target_properties(portal_response_test PROPERTIES AUTOMOC ON)
    target_include_directories(portal_response_test PRIVATE src)
    target_link_libraries(portal_response_test PRIVATE Qt6::Core Qt6::DBus Qt6::Test)
    target_compile_options(portal_response_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME portal_response COMMAND portal_response_test)
    set_tests_properties(portal_response PROPERTIES TIMEOUT 10 LABELS unit)
endif()

include(GNUInstallDirs)
install(TARGETS mistercast RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES packaging/mistercast.desktop
    DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES resources/mistercast.svg
    DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES README.md docs/linux-gamepads.md docs/linux-input.md docs/crt-geometry.md docs/icc-color.md docs/content-viewport.md
    packaging/70-mistercast-input.rules
    DESTINATION ${CMAKE_INSTALL_DOCDIR})
install(FILES COPYING LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR})

install(FILES third_party/avir/LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR}/avir)
install(FILES third_party/switchres/COPYING third_party/switchres/README.md
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/switchres)

option(MISTERCAST_BUILD_BENCHMARKS "Build the optional video processing benchmarks" OFF)
if(MISTERCAST_BUILD_BENCHMARKS)
    add_executable(viewport_benchmark tests/ViewportBenchmark.cpp)
    target_link_libraries(viewport_benchmark PRIVATE mistercast_core)
    target_compile_options(viewport_benchmark PRIVATE -Wall -Wextra -Wpedantic)
    add_executable(icc_benchmark tests/IccBenchmark.cpp)
    target_link_libraries(icc_benchmark PRIVATE mistercast_core PkgConfig::LCMS2)
    target_compile_options(icc_benchmark PRIVATE -Wall -Wextra -Wpedantic)
    add_executable(scaler_benchmark tests/ScalerBenchmark.cpp)
    target_link_libraries(scaler_benchmark PRIVATE mistercast_core)
    target_compile_options(scaler_benchmark PRIVATE -Wall -Wextra -Wpedantic)
endif()
