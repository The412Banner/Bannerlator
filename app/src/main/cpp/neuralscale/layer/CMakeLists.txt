cmake_minimum_required(VERSION 3.22.1)

add_library(VkLayer_winlator_fsr4_npu SHARED
    fsr4_layer.c
    fsr4_pipeline.c
    fsr412_lite.c
    fsr411_full_gpu.c
    fsr3_gpu.c
    sgsr2_gpu.c
    fsr4_qnn.c
    nsprep_jni.c
)

target_include_directories(VkLayer_winlator_fsr4_npu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_definitions(VkLayer_winlator_fsr4_npu PRIVATE
    VK_USE_PLATFORM_ANDROID_KHR=1
)

target_compile_options(VkLayer_winlator_fsr4_npu PRIVATE
    -O2
    -Wall
    -Wextra
    -Wno-unused-function
    -Wno-missing-field-initializers
    -fvisibility=hidden
)

target_link_libraries(VkLayer_winlator_fsr4_npu
    # not libandroid: it pulls ~250 system libraries through the game's LD_LIBRARY_PATH, where imagefs has
    # its own libcrypto, libz, libxml2, ... A failed load there makes the Vulkan loader skip the layer.
    nativewindow
    log
    dl
    m
)
