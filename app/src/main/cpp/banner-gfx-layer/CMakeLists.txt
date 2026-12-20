# Graphics tag layer: an implicit Vulkan layer staged into imagefs (ImageFsInstaller.installGfxTagLayer)
# that names the graphics API a game draws with for the HUD. Loaded by the game's Vulkan loader, not
# by the app, so it links nothing but libc/libdl and finds X11/XCB/Wayland in the game process.
add_library(banner_gfx_layer SHARED gfx_layer.c)
target_compile_options(banner_gfx_layer PRIVATE -Wall -Wextra -fvisibility=hidden)
target_link_libraries(banner_gfx_layer dl)
target_link_options(banner_gfx_layer PRIVATE -Wl,-z,max-page-size=16384)
