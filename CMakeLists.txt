cmake_minimum_required(VERSION 3.24)

project(ForzaLiveryStudio LANGUAGES CXX C)

include(CheckLanguage)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(FLS_ENABLE_CUDA "Build the optional CUDA fill accelerators" ON)
set(FLS_CUDA_AVAILABLE OFF)
if(FLS_ENABLE_CUDA)
    check_language(CUDA)
    if(CMAKE_CUDA_COMPILER)
        enable_language(CUDA)
        find_package(CUDAToolkit REQUIRED)
        set(FLS_CUDA_AVAILABLE ON)
        set(CMAKE_CUDA_STANDARD 20)
        set(CMAKE_CUDA_STANDARD_REQUIRED ON)
        set(FLS_CUDA_TARGET_PROPERTIES
            CUDA_ARCHITECTURES all-major
            CUDA_RUNTIME_LIBRARY Shared)
        if(CMAKE_GENERATOR MATCHES "^Visual Studio")
            list(APPEND FLS_CUDA_TARGET_PROPERTIES VS_GLOBAL_CudaToolkitDir "${CUDAToolkit_TARGET_DIR}")
        endif()
        if(WIN32)
            file(GLOB FLS_CUDART_DLLS
                "${CUDAToolkit_BIN_DIR}/x64/cudart64_*.dll"
                "${CUDAToolkit_BIN_DIR}/cudart64_*.dll")
            if(NOT FLS_CUDART_DLLS)
                message(FATAL_ERROR "CUDA runtime DLL was not found in ${CUDAToolkit_BIN_DIR}")
            endif()
            list(GET FLS_CUDART_DLLS 0 FLS_CUDART_DLL)
        endif()
    endif()
endif()

option(FLS_ENABLE_VULKAN "Build the optional Vulkan fill accelerators" ON)
set(FLS_VULKAN_AVAILABLE OFF)
if(FLS_ENABLE_VULKAN)
    find_package(Vulkan QUIET COMPONENTS glslc)
    if(TARGET Vulkan::Headers AND TARGET Vulkan::glslc)
        set(FLS_VULKAN_AVAILABLE ON)
        set(FLS_FILL_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/gui/fill/shaders")
        set(FLS_FILL_SHADER_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/fill_shaders")
        foreach(shader lining_score profile_fit cover_score mask_raster containment raster_rank)
            set(output "${FLS_FILL_SHADER_BUILD_DIR}/${shader}.inc")
            add_custom_command(OUTPUT "${output}"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${FLS_FILL_SHADER_BUILD_DIR}"
                COMMAND Vulkan::glslc --target-env=vulkan1.1 -O -mfmt=num
                    "${FLS_FILL_SHADER_DIR}/${shader}.comp" -o "${output}"
                DEPENDS "${FLS_FILL_SHADER_DIR}/${shader}.comp" "${FLS_FILL_SHADER_DIR}/dispatch.glsl"
                VERBATIM)
            list(APPEND FLS_FILL_SHADER_OUTPUTS "${output}")
        endforeach()
        add_custom_target(fls_fill_shaders DEPENDS ${FLS_FILL_SHADER_OUTPUTS})
    endif()
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets OpenGL OpenGLWidgets Svg)
find_package(ZLIB REQUIRED)
qt_standard_project_setup()

# Vendored potrace bitmap tracer (potracelib core only), GPLv2-or-later, which
# is compatible with this project's AGPLv3. See third_party/potrace/COPYING.
add_library(potrace STATIC
    third_party/potrace/potracelib.c
    third_party/potrace/curve.c
    third_party/potrace/trace.c
    third_party/potrace/decompose.c
)
target_include_directories(potrace PUBLIC third_party/potrace)
target_compile_definitions(potrace PRIVATE VERSION="1.16" HAVE_INTTYPES_H=1 HAVE_STDINT_H=1)
set_target_properties(potrace PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

add_library(clipper2 STATIC
    third_party/clipper2/src/clipper.engine.cpp
)
target_include_directories(clipper2 PUBLIC third_party/clipper2/include)
set_target_properties(clipper2 PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

add_library(fls_profile_compute STATIC
    src/gui/fill/fill_gpu_backend.cpp
    src/gui/fill/profile_fit_batch.cpp)
target_include_directories(fls_profile_compute PUBLIC src/gui/fill)
target_link_libraries(fls_profile_compute PUBLIC Qt6::Core)
set_target_properties(fls_profile_compute PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
if(FLS_CUDA_AVAILABLE)
    target_sources(fls_profile_compute PRIVATE src/gui/fill/profile_fit_cuda.cu src/gui/fill/lining_score.cu)
    target_compile_definitions(fls_profile_compute PUBLIC FLS_HAS_CUDA=1)
    target_compile_options(fls_profile_compute PRIVATE
        $<$<COMPILE_LANGUAGE:CUDA>:--expt-relaxed-constexpr>
        $<$<COMPILE_LANGUAGE:CUDA>:--fmad=false>
        $<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/Zc:__cplusplus>
        $<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/utf-8>)
    target_link_libraries(fls_profile_compute PRIVATE CUDA::cudart)
    set_target_properties(fls_profile_compute PROPERTIES ${FLS_CUDA_TARGET_PROPERTIES})
endif()
if(FLS_VULKAN_AVAILABLE)
    add_dependencies(fls_profile_compute fls_fill_shaders)
    target_sources(fls_profile_compute PRIVATE
        src/gui/fill/fill_vulkan.cpp
        src/gui/fill/fill_vulkan_numeric.cpp
        src/gui/fill/compact_fit_vulkan_masks.cpp
        src/gui/fill/compact_fit_vulkan_rank.cpp)
    target_compile_definitions(fls_profile_compute PRIVATE FLS_HAS_VULKAN=1)
    target_include_directories(fls_profile_compute PRIVATE "${FLS_FILL_SHADER_BUILD_DIR}")
    target_link_libraries(fls_profile_compute PRIVATE Vulkan::Headers)
endif()
if(FLS_CUDA_AVAILABLE OR FLS_VULKAN_AVAILABLE)
    target_compile_definitions(fls_profile_compute PUBLIC FLS_HAS_FILL_GPU=1)
endif()

add_library(fls_lzx STATIC third_party/libmspack/lzxd.c)
target_include_directories(fls_lzx PUBLIC third_party/libmspack)
target_compile_definitions(fls_lzx PRIVATE HAVE_INTTYPES_H=1)
set_target_properties(fls_lzx PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)

add_library(fls_core STATIC
    src/core/binary_io.cpp
    src/core/binary_io.h
    src/core/cgroup_codec.cpp
    src/core/cgroup_codec.h
    src/core/core_types.cpp
    src/core/core_types.h
    src/core/game_paths.cpp
    src/core/game_paths.h
    src/core/game_export.cpp
    src/core/azimuth_save_writer.cpp
    src/core/game_export.h
    src/core/fls_core.cpp
    src/core/fls_core.h
    src/core/header_codec.cpp
    src/core/header_codec.h
    src/core/layer.cpp
    src/core/layer.h
    src/core/contour_data.h
    src/core/mesh_data.cpp
    src/core/mesh_data.h
    src/core/visual_container.h
    src/core/flat_payload.cpp
    src/core/flat_payload.h
    src/core/nested_payload.cpp
    src/core/nested_payload.h
    src/core/livery_codec.cpp
    src/core/livery_codec.h
    src/core/livery_masks.cpp
    src/core/livery_masks.h
    src/core/car_scene.cpp
    src/core/xbox360_car.cpp
    src/core/car_scene.h
    src/core/car_part_selection.cpp
    src/core/car_part_selection.h
    src/core/matrix_math.cpp
    src/core/matrix_math.h
    src/core/material_hashes.h
    src/core/manufacturer_colors.cpp
    src/core/manufacturer_colors.h
    src/core/model_bundle.cpp
    src/core/model_bundle.h
    src/core/model_geometry.cpp
    src/core/model_geometry.h
    src/core/model_material.cpp
    src/core/model_material.h
    src/core/paint_finish_catalog.cpp
    src/core/paint_finish_catalog.h
    src/core/paint_database.cpp
    src/core/paint_database.h
    src/core/positional_paint.cpp
    src/core/positional_paint.h
    src/core/project_codec.cpp
    src/core/project_codec.h
    src/core/raster_decals.cpp
    src/core/raster_decals.h
    src/core/scene_codec.cpp
    src/core/scene_codec.h
    src/core/shape_name_store.cpp
    src/core/shape_name_store.h
    src/core/shape_registry.cpp
    src/core/shape_registry.h
    src/core/swatchbin.cpp
    src/core/swatchbin.h
    src/core/vinyl_decoder.cpp
    src/core/vinyl_decoder.h
    src/core/vinyl_encoding.cpp
    src/core/vinyl_encoding.h
    src/core/vinyl_framing.cpp
    src/core/vinyl_framing.h
    src/core/vinyl_flattener.cpp
    src/core/vinyl_flattener.h
    src/core/vinyl_scene_import.cpp
    src/core/vinyl_scene_import.h
    src/core/wgs_save_reader.cpp
    src/core/wgs_save_reader.h
    src/core/wgs_save_writer.cpp
    src/core/wgs_save_writer.h
    src/core/zip_extract.cpp
    src/core/zip_extract.h
    src/core/xmem_lzx.cpp
    src/core/xmem_lzx.h
    src/core/xbox360_crypto.cpp
    src/core/xbox360_crypto.h
    src/core/xbox360_vinyl.cpp
    src/core/xbox360_vinyl.h
)

target_link_libraries(fls_core
    PUBLIC
        Qt6::Core
        Qt6::Gui
        ZLIB::ZLIB
    PRIVATE
        fls_lzx
)

if(WIN32)
    target_link_libraries(fls_core PUBLIC d3d11 d3dcompiler PRIVATE advapi32 bcrypt)
else()
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    target_link_libraries(fls_core PRIVATE OpenSSL::Crypto)
endif()

target_include_directories(fls_core PUBLIC src/core)

option(FLS_PRIVACY_POLICY "Deny importing locked game content in public builds" ON)
option(FLS_BUILD_HELPER_TOOLS "Build console helper tools" OFF)
option(FLS_BUILD_LIVERY_COMPARE "Build livery compare helper when helper tools are enabled" OFF)
option(FLS_BUILD_TESTS "Build test executables" OFF)
option(FLS_ENABLE_IMGGEN_MENU "Expose experimental ImgGen menu" OFF)
option(ENFORCE_SHAPE_LIMITS "Enforce per-section livery shape limits during export" ON)

if(FLS_BUILD_TESTS)
    enable_testing()
endif()

target_compile_definitions(fls_core
    PUBLIC
        FLS_PRIVACY_POLICY=$<BOOL:${FLS_PRIVACY_POLICY}>
        ENFORCE_SHAPE_LIMITS=$<BOOL:${ENFORCE_SHAPE_LIMITS}>
)

if(FLS_BUILD_HELPER_TOOLS AND FLS_BUILD_LIVERY_COMPARE)
    # Console harness: diff a decoded C_livery against the in-game per-section
    # C_group exports (the ground truth for group decoding). Core-only, no GUI deps.
    add_executable(fls_livery_compare
        tools/livery_compare/main.cpp
    )
    target_link_libraries(fls_livery_compare PRIVATE fls_core Qt6::Core)
endif()

if(FLS_BUILD_HELPER_TOOLS)
    # Console harness: decode a .modelbin and print mesh/vertex/index counts and bounds
    # to sanity-check the geometry decoder against ForzaTechStudio. Core-only, no GUI.
    add_executable(fls_model_dump
        tools/model_dump/main.cpp
    )
    target_link_libraries(fls_model_dump PRIVATE fls_core Qt6::Core)

    # Console harness: decode built-in decal swatchbins into one indexed RGBA pack.
    add_executable(fls_pack_decals
        tools/pack_decals/main.cpp
    )
    target_link_libraries(fls_pack_decals PRIVATE fls_core Qt6::Core)

    add_executable(fls_pack_xbox360_shapes
        tools/pack_xbox360_shapes/main.cpp
    )
    target_link_libraries(fls_pack_xbox360_shapes PRIVATE fls_core Qt6::Core)
    add_executable(fls_fit_shape_remappings tools/fit_shape_remappings/main.cpp)
    target_link_libraries(fls_fit_shape_remappings PRIVATE Qt6::Core Qt6::Gui)

    # Console harness: decode livery paint-finish materials and print the resolved
    # render parameters, to trace mis-shaded finishes back to their materialbin values.
    add_executable(fls_finish_dump
        tools/finish_dump/main.cpp
    )
    target_link_libraries(fls_finish_dump PRIVATE fls_core Qt6::Core)

endif()

set(FORZA_LIVERY_STUDIO_TARGET ForzaLiveryStudio)

qt6_wrap_cpp(fls_editor_state_moc src/gui/state/editor_state.h)
qt_add_library(fls_editor_ui STATIC
    ${fls_editor_state_moc}
    src/gui/app/car_registry.cpp
    src/gui/app/car_registry.h
    src/gui/app/dock_chrome.cpp
    src/gui/app/dock_chrome.h
    src/gui/app/gui_assets.cpp
    src/gui/app/gui_assets.h
    src/gui/app/gui_constants.h
    src/gui/app/main_window.cpp
    src/gui/app/main_window.h
    src/gui/app/main_window_internal.h
    src/gui/app/main_window_edit.cpp
    src/gui/app/main_window_mesh_fill.cpp
    src/gui/app/main_window_io.cpp
    src/gui/app/main_window_svg_export.cpp
    src/gui/app/main_window_project.cpp
    src/gui/app/main_window_ui.cpp
    src/gui/app/main_window_tools.cpp
    src/gui/app/perf_utils.h
    src/gui/app/settings_dialog.cpp
    src/gui/app/settings_dialog.h
    src/gui/app/system_integration.cpp
    src/gui/app/system_integration.h
    src/gui/app/title_menu_bar.cpp
    src/gui/app/title_menu_bar.h
    src/gui/app/theme_manager.cpp
    src/gui/app/theme_manager.h
    src/gui/app/theme_toolbar.cpp
    src/gui/app/theme_toolbar.h
    src/gui/key_bindings.cpp
    src/gui/key_bindings.h
    src/gui/state/editor_state.cpp
    src/gui/state/editor_state_commands.cpp
    src/gui/state/editor_state.h
    src/gui/state/editor_state_clipboard.cpp
    src/gui/state/editor_state_grouping.cpp
    src/gui/state/editor_state_selection.cpp
    src/gui/state/editor_state_snapshot.cpp
    src/gui/state/layer_tree_model.cpp
    src/gui/state/layer_tree_model.h
    src/gui/state/scene_view.h
    src/gui/canvas/canvas_tools.cpp
    src/gui/canvas/canvas_tools.h
    src/gui/canvas/car_model_renderer.cpp
    src/gui/canvas/car_model_renderer.h
    src/gui/canvas/car_unwrap_overlay.h
    src/gui/canvas/car_paint_geometry.h
    src/gui/canvas/car_unwrap_overlay_cache.cpp
    src/gui/canvas/car_unwrap_overlay_cache.h
    src/gui/fill/bucket_fill.cpp
    src/gui/fill/bucket_fill.h
    src/gui/fill/svg_vector_objects.cpp
    src/gui/fill/svg_vector_objects.h
    src/gui/fill/compact_fit.cpp
    src/gui/fill/compact_fit_whole_shapes.cpp
    src/gui/fill/compact_fit_coordinates.cpp
    src/gui/fill/compact_fit_coordinates.h
    src/gui/fill/compact_fit_reduction.cpp
    src/gui/fill/profile_fit.cpp
    src/gui/fill/profile_fit.h
    src/gui/fill/greedy_cover.h
    src/gui/fill/compact_fit_quality.cpp
    src/gui/fill/compact_fit_quality.h
    src/gui/fill/compact_fit_gpu_rank.h
    src/gui/fill/compact_fit.h
    src/gui/fill/compact_fit_catalog.h
    src/gui/fill/compact_fit_catalog.cpp
    src/gui/fill/compact_fit_geometry.cpp
    src/gui/fill/compact_fit_leeway.cpp
    src/gui/fill/contour_leeway.cpp
    src/gui/fill/contour_leeway.h
    src/gui/fill/compact_fit_catalog_internal.h
    src/gui/fill/fill_contour.h
    src/gui/canvas/drag_cursors.cpp
    src/gui/canvas/drag_cursors.h
    src/gui/canvas/native_shape_renderer.cpp
    src/gui/canvas/native_shape_renderer.h
    src/gui/fill/lining_fill.cpp
    src/gui/fill/lining_fill.h
    src/gui/fill/lining_solver.cpp
    src/gui/fill/thin_fit.cpp
    src/gui/fill/thin_fit_spans.cpp
    src/gui/fill/thin_fit_spans.h
    src/gui/fill/thin_fit.h
    src/gui/fill/cubic_contour.cpp
    src/gui/fill/pen_fill.cpp
    src/gui/fill/contour_mesh.cpp
    src/gui/fill/contour_mesh_simplify.cpp
    src/gui/fill/contour_mesh_simplify.h
    src/gui/fill/mesh_edit.cpp
    src/gui/fill/mesh_edit.h
    src/gui/fill/mesh_fill.cpp
    src/gui/fill/mesh_fill.h
    src/gui/fill/contour_mesh.h
    src/gui/fill/contour_partition.cpp
    src/gui/fill/contour_partition.h
    src/gui/fill/contour_mesh_diagnostics.cpp
    src/gui/fill/contour_mesh_diagnostics.h
    src/gui/fill/contour_transform.cpp
    src/gui/fill/contour_transform.h
    src/gui/fill/pen_fill.h
    src/gui/fill/polygon_mesh.cpp
    src/gui/fill/polygon_mesh.h
    src/gui/fill/region_extract.cpp
    src/gui/fill/region_extract.h
    src/gui/fill/region_fill.cpp
    src/gui/fill/region_fill.h
    src/gui/fill/region_fill_batch.cpp
    src/gui/fill/region_layer_plan.cpp
    src/gui/fill/region_layer_plan.h
    src/gui/canvas/project_canvas.cpp
    src/gui/canvas/project_canvas_bucket.cpp
    src/gui/canvas/project_canvas_pen.cpp
    src/gui/canvas/color_edge_snap.cpp
    src/gui/canvas/color_edge_snap.h
    src/gui/canvas/project_canvas_mesh.cpp
    src/gui/canvas/project_canvas.h
    src/gui/canvas/project_canvas_internal.h
    src/gui/canvas/selection_geometry.cpp
    src/gui/canvas/selection_geometry.h
    src/gui/canvas/geometry_snap.cpp
    src/gui/canvas/geometry_snap.h
    src/gui/canvas/project_canvas_snapping.cpp
    src/gui/canvas/project_canvas_hit.cpp
    src/gui/canvas/project_canvas_drag.cpp
    src/gui/canvas/project_canvas_cursor.cpp
    src/gui/canvas/project_canvas_paint.cpp
    src/gui/canvas/project_canvas_events.cpp
    src/gui/widgets/car_preview_widget.cpp
    src/gui/widgets/car_preview_parts.cpp
    src/gui/widgets/car_preview_wheels.cpp
    src/gui/widgets/car_preview_wheels.h
    src/gui/widgets/part_radial_selector.cpp
    src/gui/widgets/part_radial_selector.h
    src/gui/widgets/car_preview_widget.h
    src/gui/widgets/car_paint_catalog.cpp
    src/gui/widgets/car_paint_catalog.h
    src/gui/widgets/browser_scroll.cpp
    src/gui/widgets/browser_scroll.h
    src/gui/widgets/browser_tile_palette.h
    src/gui/widgets/recent_folders_combo_box.cpp
    src/gui/widgets/recent_folders_combo_box.h
    src/gui/widgets/paint_color_popup.cpp
    src/gui/widgets/paint_color_popup.h
    src/gui/widgets/clipboard_buffer_widget.cpp
    src/gui/widgets/clipboard_buffer_widget.h
    src/gui/widgets/color_palette_widget.cpp
    src/gui/widgets/color_palette_widget.h
    src/gui/widgets/browser_scroll.cpp
    src/gui/widgets/browser_scroll.h
    src/gui/widgets/export_asset_dialog.cpp
    src/gui/widgets/export_asset_dialog.h
    src/gui/widgets/file_picker_style.cpp
    src/gui/widgets/file_picker_style.h
    src/gui/widgets/font_glyphs.cpp
    src/gui/widgets/font_glyphs.h
    src/gui/widgets/header_metadata_widget.cpp
    src/gui/widgets/header_metadata_widget.h
    src/gui/widgets/image_io.cpp
    src/gui/widgets/image_io.h
    src/gui/widgets/image_preprocess_dialog.cpp
    src/gui/widgets/image_preprocess_dialog.h
    src/gui/widgets/image_preprocessor.cpp
    src/gui/widgets/image_preprocessor.h
    src/gui/widgets/import_asset_dialog.cpp
    src/gui/widgets/import_asset_dialog.h
    src/gui/widgets/import_locations.cpp
    src/gui/widgets/import_locations.h
    src/gui/widgets/layer_state_delegate.cpp
    src/gui/widgets/layer_state_delegate.h
    src/gui/widgets/layer_tree_view.cpp
    src/gui/widgets/layer_tree_view.h
    src/gui/widgets/livery_section_bar.cpp
    src/gui/widgets/livery_section_bar.h
    src/gui/widgets/tool_settings_widget.cpp
    src/gui/widgets/tool_settings_widget.h
    src/gui/widgets/property_panel.cpp
    src/gui/widgets/property_panel.h
    src/gui/widgets/shape_geometry_store.cpp
    src/gui/widgets/shape_geometry_store.h
    src/gui/widgets/shapes_browser_widget.cpp
    src/gui/widgets/shapes_browser_widget.h
)

qt_add_executable(${FORZA_LIVERY_STUDIO_TARGET} WIN32 src/main.cpp)
target_link_libraries(${FORZA_LIVERY_STUDIO_TARGET} PRIVATE fls_editor_ui)

if(FLS_CUDA_AVAILABLE OR FLS_VULKAN_AVAILABLE)
    target_sources(fls_editor_ui PRIVATE src/gui/fill/compact_fit_gpu_dispatch.cpp)
endif()
if(FLS_VULKAN_AVAILABLE)
    target_compile_definitions(fls_editor_ui PRIVATE FLS_HAS_VULKAN=1)
endif()

if(FLS_CUDA_AVAILABLE)
    target_sources(fls_editor_ui PRIVATE
        src/gui/fill/compact_fit_gpu_rank.cu
    )
    target_compile_definitions(
        fls_editor_ui PRIVATE FLS_HAS_CUDA=1)
    target_compile_options(fls_editor_ui PRIVATE
        $<$<COMPILE_LANGUAGE:CUDA>:--expt-relaxed-constexpr>
        $<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/Zc:__cplusplus>
        $<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/utf-8>
    )
    target_link_libraries(
        fls_editor_ui PUBLIC CUDA::cudart)
    set_target_properties(fls_editor_ui PROPERTIES ${FLS_CUDA_TARGET_PROPERTIES})
    if(WIN32)
        add_custom_command(TARGET ${FORZA_LIVERY_STUDIO_TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${FLS_CUDART_DLL}"
                "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>"
        )
    endif()
endif()

target_include_directories(fls_editor_ui PUBLIC
    src
    src/gui/app
    src/gui/state
    src/gui/canvas
    src/gui/fill
    src/gui/widgets
)
target_include_directories(fls_editor_ui SYSTEM PRIVATE third_party/cdt/include)

target_link_libraries(fls_editor_ui
    PUBLIC
        fls_core
        fls_profile_compute
        clipper2
        potrace
        Qt6::Gui
        Qt6::Widgets
        Qt6::OpenGL
        Qt6::OpenGLWidgets
        Qt6::Svg
)

target_compile_definitions(fls_editor_ui
    PRIVATE
        FLS_ENABLE_IMGGEN_MENU=$<BOOL:${FLS_ENABLE_IMGGEN_MENU}>
)

add_executable(fls_part_radial_selector_tests EXCLUDE_FROM_ALL tools/tests/part_radial_selector/main.cpp)
target_link_libraries(fls_part_radial_selector_tests PRIVATE fls_editor_ui)
if(WIN32)
    add_custom_command(TARGET fls_part_radial_selector_tests POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:fls_part_radial_selector_tests>/platforms"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${Qt6_DIR}/../../Qt6/plugins/platforms/qminimal.dll"
            "$<TARGET_FILE_DIR:fls_part_radial_selector_tests>/platforms/qminimal.dll")
endif()
add_executable(fls_car_part_selection_tests EXCLUDE_FROM_ALL tools/tests/car_part_selection/main.cpp)
target_link_libraries(fls_car_part_selection_tests PRIVATE fls_core)
add_executable(fls_car_wheel_preview_tests EXCLUDE_FROM_ALL tools/tests/car_wheel_preview/main.cpp)
target_link_libraries(fls_car_wheel_preview_tests PRIVATE fls_editor_ui)

if(FLS_BUILD_TESTS)
    set_target_properties(fls_part_radial_selector_tests fls_car_part_selection_tests
        PROPERTIES EXCLUDE_FROM_ALL FALSE)
    add_executable(fls_profile_compute_tests tools/tests/profile_fit_compute/main.cpp)
    target_link_libraries(fls_profile_compute_tests PRIVATE fls_profile_compute)
    if(FLS_CUDA_AVAILABLE AND WIN32)
        add_custom_command(TARGET fls_profile_compute_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FLS_CUDART_DLL}"
                "$<TARGET_FILE_DIR:fls_profile_compute_tests>")
    endif()
    add_test(NAME profile_compute COMMAND fls_profile_compute_tests)
    add_executable(fls_compact_fit_tests
        tools/tests/compact_fit/main.cpp
        src/gui/fill/thin_fit.cpp
        src/gui/fill/thin_fit_spans.cpp
        src/gui/fill/lining_fill.cpp
        src/gui/fill/lining_solver.cpp
        src/gui/fill/compact_fit.cpp
        src/gui/fill/compact_fit_constructive.cpp
        src/gui/fill/compact_fit_whole_shapes.cpp
        src/gui/fill/compact_fit_coordinates.cpp
        src/gui/fill/compact_fit_reduction.cpp
        src/gui/fill/profile_fit.cpp
        src/gui/fill/compact_fit_quality.cpp
        src/gui/fill/compact_fit_gpu_rank.h
        src/gui/fill/legacy_catalog_cover.cpp
        src/gui/fill/legacy_catalog_cover_compact.cpp
        src/gui/fill/compact_fit_catalog.cpp
        src/gui/fill/compact_fit_geometry.cpp
        src/gui/fill/compact_fit_leeway.cpp
        src/gui/fill/contour_leeway.cpp
        src/gui/fill/cubic_contour.cpp
        src/gui/fill/pen_fill.cpp
        src/gui/fill/polygon_mesh.cpp
        src/gui/widgets/shape_geometry_store.cpp
    )
    target_include_directories(fls_compact_fit_tests PRIVATE
        src/gui/fill src/gui/widgets
    )
    target_compile_definitions(fls_compact_fit_tests PRIVATE
        FLS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(fls_compact_fit_tests PRIVATE
        fls_core fls_profile_compute clipper2 Qt6::Core Qt6::Gui
    )
    if(FLS_CUDA_AVAILABLE OR FLS_VULKAN_AVAILABLE)
        target_sources(fls_compact_fit_tests PRIVATE src/gui/fill/compact_fit_gpu_dispatch.cpp)
    endif()
    if(FLS_VULKAN_AVAILABLE)
        target_compile_definitions(fls_compact_fit_tests PRIVATE FLS_HAS_VULKAN=1)
    endif()
    if(FLS_CUDA_AVAILABLE)
        target_sources(fls_compact_fit_tests PRIVATE
            src/gui/fill/compact_fit_gpu_rank.cu)
        target_compile_definitions(fls_compact_fit_tests PRIVATE FLS_HAS_CUDA=1)
        target_compile_options(fls_compact_fit_tests PRIVATE
            $<$<COMPILE_LANGUAGE:CUDA>:--expt-relaxed-constexpr>
            $<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/Zc:__cplusplus>
            $<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/utf-8>)
        target_link_libraries(fls_compact_fit_tests PRIVATE CUDA::cudart)
        set_target_properties(fls_compact_fit_tests PROPERTIES ${FLS_CUDA_TARGET_PROPERTIES})
    endif()
    if(FLS_CUDA_AVAILABLE AND WIN32)
        add_custom_command(TARGET fls_compact_fit_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FLS_CUDART_DLL}"
                "$<TARGET_FILE_DIR:fls_compact_fit_tests>")
    endif()
    add_test(NAME legacy_catalog_cover COMMAND fls_compact_fit_tests)
    add_test(NAME compact_adaptive_budget COMMAND fls_compact_fit_tests --adaptive-budget-tests)
    add_test(NAME compact_fit COMMAND fls_compact_fit_tests --compact-tests)
    add_test(NAME compact_shape_configuration COMMAND fls_compact_fit_tests --shape-config-tests)
    add_test(NAME compact_comparison_projects COMMAND fls_compact_fit_tests --comparison-project-tests)
    add_test(NAME profile_fit COMMAND fls_compact_fit_tests --profile-tests)
    add_test(NAME compact_scale_consistency COMMAND fls_compact_fit_tests --scale-consistency-tests)
    add_test(NAME compact_affine_whole_shapes COMMAND fls_compact_fit_tests --affine-whole-shape-tests)
    add_test(NAME compact_corner_correspondence COMMAND fls_compact_fit_tests --corner-correspondence-tests)
    add_test(NAME compact_multi_corner_leeway COMMAND fls_compact_fit_tests --multi-corner-leeway-tests)
    add_test(NAME compact_region_coverage_scaling COMMAND fls_compact_fit_tests --region-coverage-scaling-tests)
    add_test(NAME leeway_contours COMMAND fls_compact_fit_tests --leeway-contour-tests)
    add_test(NAME leeway_geometry COMMAND fls_compact_fit_tests --leeway-geometry-tests)
    add_test(NAME thin_region_fit COMMAND fls_compact_fit_tests --thin-tests)
    add_test(NAME failed_fill_retention COMMAND fls_compact_fit_tests --failed-fill-tests)
    add_test(NAME compact_fast_quality COMMAND fls_compact_fit_tests --fast-quality-tests)
    add_test(NAME compact_search COMMAND fls_compact_fit_tests --compact-search-tests)
    add_test(NAME compact_coverage_repair COMMAND fls_compact_fit_tests --coverage-repair-tests)
    add_test(NAME compact_interior_coverage COMMAND fls_compact_fit_tests --interior-coverage-tests)
    add_test(NAME compact_cubic_interior COMMAND fls_compact_fit_tests --cubic-interior-tests)
    add_test(NAME compact_cornered_interior COMMAND fls_compact_fit_tests --cornered-interior-tests)
    if(FLS_CUDA_AVAILABLE)
        add_test(NAME compact_contour_polish COMMAND fls_compact_fit_tests --contour-polish-tests
            --shape-config "${CMAKE_CURRENT_SOURCE_DIR}/assets/compact_fit_shapes.json")
        add_test(NAME compact_cluster_compaction COMMAND fls_compact_fit_tests --cluster-compaction-tests
            --shape-config "${CMAKE_CURRENT_SOURCE_DIR}/assets/compact_fit_shapes.json")
    endif()
    add_test(NAME release_shape_catalog COMMAND fls_compact_fit_tests --release-catalog-test)
    add_test(NAME gui_asset_deployment COMMAND "${CMAKE_COMMAND}"
        "-DFLS_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/tests"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/deploy_gui_assets/main.cmake")
    add_executable(fls_behavior_settings_tests tools/tests/behavior_settings/main.cpp src/gui/app/theme_manager.cpp)
    target_include_directories(fls_behavior_settings_tests PRIVATE src/gui/app)
    target_link_libraries(fls_behavior_settings_tests PRIVATE fls_core Qt6::Core Qt6::Gui Qt6::Widgets)
    add_test(NAME behavior_settings COMMAND fls_behavior_settings_tests)
    add_executable(fls_car_registry_tests tools/tests/car_registry/main.cpp)
    target_link_libraries(fls_car_registry_tests PRIVATE fls_editor_ui)
    add_test(NAME car_registry COMMAND fls_car_registry_tests)
    set_tests_properties(car_registry PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    add_executable(fls_selection_geometry_tests tools/tests/selection_geometry/main.cpp src/gui/canvas/selection_geometry.cpp)
    target_include_directories(fls_selection_geometry_tests PRIVATE src/gui/canvas src/gui/widgets)
    target_link_libraries(fls_selection_geometry_tests PRIVATE Qt6::Core Qt6::Gui)
    add_test(NAME selection_geometry COMMAND fls_selection_geometry_tests)
    add_executable(fls_color_edge_snap_tests tools/tests/color_edge_snap/main.cpp src/gui/canvas/color_edge_snap.cpp)
    target_include_directories(fls_color_edge_snap_tests PRIVATE src/gui/canvas)
    target_link_libraries(fls_color_edge_snap_tests PRIVATE Qt6::Core Qt6::Gui)
    add_test(NAME color_edge_snap COMMAND fls_color_edge_snap_tests)
    add_executable(fls_gui_command_tests tools/tests/gui_command/main.cpp)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    target_link_libraries(fls_gui_command_tests PRIVATE Qt6::Test)
    add_executable(fls_mesh_edit_tests tools/tests/mesh_edit/main.cpp)
    target_link_libraries(fls_mesh_edit_tests PRIVATE fls_editor_ui)
    add_test(NAME mesh_edit COMMAND fls_mesh_edit_tests)
    add_executable(fls_mesh_fill_tests tools/tests/mesh_fill/main.cpp)
    target_link_libraries(fls_mesh_fill_tests PRIVATE fls_editor_ui)
    target_compile_definitions(fls_mesh_fill_tests PRIVATE FLS_MESH_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/fixtures")
    add_test(NAME mesh_fill COMMAND fls_mesh_fill_tests)
    add_test(NAME mesh_fill_logged_quality COMMAND fls_mesh_fill_tests --logged)
    add_test(NAME mesh_fill_logged_full COMMAND fls_mesh_fill_tests --logged-full)
    set_tests_properties(mesh_fill PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(mesh_fill_logged_quality mesh_fill_logged_full PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" LABELS "slow" RUN_SERIAL TRUE)
    add_executable(fls_contour_mesh_tests tools/tests/contour_mesh/main.cpp)
    target_link_libraries(fls_contour_mesh_tests PRIVATE fls_editor_ui)
    target_compile_definitions(fls_contour_mesh_tests PRIVATE FLS_CONTOUR_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/fixtures")
    add_test(NAME contour_mesh COMMAND fls_contour_mesh_tests)
    add_test(NAME contour_mesh_logged_growth COMMAND fls_contour_mesh_tests --logged-growth)
    add_test(NAME contour_mesh_logged_divergence COMMAND fls_contour_mesh_tests --logged-divergence)
    add_test(NAME contour_mesh_logged_interior COMMAND fls_contour_mesh_tests --logged-interior)
    add_test(NAME contour_mesh_logged_interior_subset COMMAND fls_contour_mesh_tests --logged-interior-subset)
    add_test(NAME contour_mesh_logged_simplification COMMAND fls_contour_mesh_tests --logged-simplification)
    add_test(NAME contour_mesh_logged_overlap_simplification COMMAND fls_contour_mesh_tests --logged-overlap-simplification)
    target_link_libraries(fls_gui_command_tests PRIVATE fls_editor_ui)
    if(WIN32)
        foreach(gui_test_target IN ITEMS fls_gui_command_tests fls_mesh_edit_tests fls_mesh_fill_tests)
            add_custom_command(TARGET ${gui_test_target} POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${gui_test_target}>/platforms"
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${Qt6_DIR}/../../Qt6/plugins/platforms/qminimal.dll"
                    "$<TARGET_FILE_DIR:${gui_test_target}>/platforms/qminimal.dll")
        endforeach()
    endif()
    add_test(NAME gui_commands COMMAND fls_gui_command_tests)
    add_test(NAME layer_selection COMMAND fls_gui_command_tests --layer-selection)
    add_test(NAME pen_snapping_history COMMAND fls_gui_command_tests --pen-snapping-history)
    set_tests_properties(gui_commands layer_selection PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    add_executable(fls_gui_startup_tests tools/tests/gui_startup/main.cpp)
    target_link_libraries(fls_gui_startup_tests PRIVATE fls_editor_ui)
    add_test(NAME gui_startup COMMAND fls_gui_startup_tests)
    add_test(NAME dock_layout COMMAND fls_gui_startup_tests --dock-layout)
    set_tests_properties(gui_startup dock_layout PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    if(WIN32)
        set_tests_properties(dock_layout PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows")
    endif()
    add_executable(fls_editor_selection_tests
        ${fls_editor_state_moc}
        tools/tests/editor_selection/main.cpp
        src/gui/state/editor_state.h
        src/gui/state/editor_state.cpp
        src/gui/state/editor_state_commands.cpp
        src/gui/state/editor_state_selection.cpp
        src/gui/state/editor_state_snapshot.cpp
        src/gui/state/editor_state_clipboard.cpp
        src/gui/state/editor_state_grouping.cpp)
    set_target_properties(fls_editor_selection_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
    target_include_directories(fls_editor_selection_tests PRIVATE src/gui/state src/gui/widgets src/gui/fill src/gui/app)
    target_link_libraries(fls_editor_selection_tests PRIVATE fls_editor_ui)
    add_test(NAME editor_selection COMMAND fls_editor_selection_tests)
    add_test(NAME profile_fit_manual COMMAND fls_compact_fit_tests --profile-fit
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/fixtures/catalog_cover_manual.json" 8)
    add_test(NAME profile_fit_large COMMAND fls_compact_fit_tests --profile-fit
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/fixtures/catalog_cover_large.json" 8)
    set_tests_properties(profile_fit_manual profile_fit_large PROPERTIES LABELS "slow")

    add_executable(fls_wgs_save_reader_tests
        tools/tests/wgs_save_reader/main.cpp
    )
    target_link_libraries(fls_wgs_save_reader_tests PRIVATE
        fls_core
        Qt6::Core
    )
    add_test(NAME wgs_save_reader COMMAND fls_wgs_save_reader_tests)

    add_executable(fls_vinyl_decoder_tests
        tools/tests/vinyl_decoder/main.cpp
    )
    target_link_libraries(fls_vinyl_decoder_tests PRIVATE
        fls_core
        Qt6::Core
    )
    add_test(NAME vinyl_decoder COMMAND fls_vinyl_decoder_tests)

    add_executable(fls_vinyl_framing_tests tools/tests/vinyl_framing/main.cpp)
    target_link_libraries(fls_vinyl_framing_tests PRIVATE fls_core Qt6::Core)
    add_test(NAME vinyl_framing COMMAND fls_vinyl_framing_tests)

    add_executable(fls_livery_logo_encoder_tests
        tools/tests/livery_logo_encoder/main.cpp
    )
    target_link_libraries(fls_livery_logo_encoder_tests PRIVATE
        fls_core
        Qt6::Core
    )
    add_test(NAME livery_logo_encoder COMMAND fls_livery_logo_encoder_tests)

    add_executable(fls_game_export_tests tools/tests/game_export/main.cpp)
    target_link_libraries(fls_game_export_tests PRIVATE fls_core Qt6::Core)
    add_test(NAME game_export COMMAND fls_game_export_tests)
    add_executable(fls_positional_paint_tests tools/tests/positional_paint/main.cpp)
    target_link_libraries(fls_positional_paint_tests PRIVATE fls_core Qt6::Core)
    target_compile_definitions(fls_positional_paint_tests PRIVATE FLS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME positional_paint COMMAND fls_positional_paint_tests)
    add_executable(fls_zip_extract_tests tools/tests/zip_extract/main.cpp)
    target_link_libraries(fls_zip_extract_tests PRIVATE fls_core Qt6::Core ZLIB::ZLIB)
    target_compile_definitions(fls_zip_extract_tests PRIVATE FLS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME zip_extract COMMAND fls_zip_extract_tests)
    add_executable(fls_livery_mask_tests tools/tests/livery_masks/main.cpp)
    target_link_libraries(fls_livery_mask_tests PRIVATE fls_core Qt6::Core)
    add_test(NAME livery_masks COMMAND fls_livery_mask_tests)
    add_executable(fls_car_unwrap_cache_tests tools/tests/car_unwrap_cache/main.cpp)
    target_link_libraries(fls_car_unwrap_cache_tests PRIVATE fls_editor_ui)
    add_test(NAME car_unwrap_cache COMMAND fls_car_unwrap_cache_tests)
    add_test(NAME part_radial_selector COMMAND fls_part_radial_selector_tests)
    add_test(NAME car_part_selection COMMAND fls_car_part_selection_tests)
    add_executable(fls_paint_finish_tests tools/tests/paint_finishes/main.cpp)
    target_link_libraries(fls_paint_finish_tests PRIVATE fls_core Qt6::Core)
    add_test(NAME paint_finishes COMMAND fls_paint_finish_tests)
    add_executable(fls_paint_controls_tests tools/tests/paint_controls/main.cpp)
    target_link_libraries(fls_paint_controls_tests PRIVATE fls_editor_ui)
    if(WIN32)
        add_custom_command(TARGET fls_paint_controls_tests POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:fls_paint_controls_tests>/platforms"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${Qt6_DIR}/../../Qt6/plugins/platforms/qminimal.dll"
                "$<TARGET_FILE_DIR:fls_paint_controls_tests>/platforms/qminimal.dll")
    endif()
    add_test(NAME paint_controls COMMAND fls_paint_controls_tests)
    set_tests_properties(paint_controls PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    if(WIN32)
        add_executable(fls_swatchbin_tests tools/tests/swatchbin/main.cpp)
        target_link_libraries(fls_swatchbin_tests PRIVATE fls_core Qt6::Core)
        add_test(NAME swatchbin COMMAND fls_swatchbin_tests)
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/fm23")
        add_test(NAME game_fm23_samples COMMAND fls_game_export_tests --fm23-samples
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fm23")
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/FH6 to FH5/BA MOMOI&MIDORI(MAID).3so"
       AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/FH6 to FH5/maid-fh5-converted")
        add_test(NAME game_fh5_framing_reference COMMAND fls_game_export_tests --fh5-framing-reference
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/FH6 to FH5/BA MOMOI&MIDORI(MAID).3so"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/FH6 to FH5/maid-fh5-converted")
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder roundtrip/complex livery")
        add_test(NAME game_complex_references COMMAND fls_game_export_tests --complex-references
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder roundtrip/complex livery")
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder roundtrip/1 livery per game")
        add_test(NAME game_native_references COMMAND fls_game_export_tests --references
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder roundtrip/1 livery per game")
    endif()

    add_executable(fls_game_roundtrip_tests
        ${fls_editor_state_moc}
        tools/tests/game_roundtrip/main.cpp
        src/gui/state/editor_state.h
        src/gui/state/editor_state.cpp
        src/gui/state/editor_state_commands.cpp
        src/gui/state/editor_state_clipboard.cpp
        src/gui/state/editor_state_grouping.cpp
        src/gui/state/editor_state_selection.cpp
        src/gui/state/editor_state_snapshot.cpp)
    target_include_directories(fls_game_roundtrip_tests PRIVATE
        src/gui/app src/gui/state src/gui/widgets src/gui/fill)
    target_link_libraries(fls_game_roundtrip_tests PRIVATE fls_editor_ui)
    add_test(NAME game_project_roundtrip COMMAND fls_game_roundtrip_tests)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/Forza Livery.3so")
        add_test(NAME game_project_roundtrip_affine_fixture COMMAND fls_game_roundtrip_tests
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/Forza Livery.3so")
    endif()
    add_executable(fls_export_target_tests tools/tests/export_target/main.cpp)
    target_link_libraries(fls_export_target_tests PRIVATE fls_editor_ui)
    if(WIN32)
        add_custom_command(TARGET fls_export_target_tests POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory
                "$<TARGET_FILE_DIR:fls_export_target_tests>/platforms"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${Qt6_DIR}/../../Qt6/plugins/platforms/qoffscreen.dll"
                "$<TARGET_FILE_DIR:fls_export_target_tests>/platforms/qoffscreen.dll")
    endif()
    add_test(NAME export_target COMMAND fls_export_target_tests)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder roundtrip")
        add_test(NAME game_project_roundtrip_fixtures
            COMMAND fls_game_roundtrip_tests
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/encoder roundtrip")
    endif()

    add_executable(fls_wgs_save_writer_tests tools/tests/wgs_save_writer/main.cpp)
    target_link_libraries(fls_wgs_save_writer_tests PRIVATE fls_core Qt6::Core)
    add_test(NAME wgs_save_writer COMMAND fls_wgs_save_writer_tests)

    add_executable(fls_contour_figure_tests
        ${fls_editor_state_moc}
        tools/tests/contour_figure/main.cpp
        src/gui/widgets/property_panel.cpp
        src/gui/app/gui_assets.cpp
        src/gui/app/theme_manager.cpp
        src/gui/state/editor_state.h
        src/gui/state/editor_state.cpp
        src/gui/state/editor_state_commands.cpp
        src/gui/state/editor_state_selection.cpp
        src/gui/state/editor_state_snapshot.cpp
        src/gui/state/editor_state_clipboard.cpp
        src/gui/state/editor_state_grouping.cpp
    )
    set_target_properties(fls_contour_figure_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF)
    target_include_directories(fls_contour_figure_tests PRIVATE
        src/gui/state src/gui/app src/gui/widgets src/gui/fill src/gui/canvas)
    target_link_libraries(fls_contour_figure_tests PRIVATE fls_editor_ui)
    if(WIN32)
        add_custom_command(TARGET fls_contour_figure_tests POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory
                "$<TARGET_FILE_DIR:fls_contour_figure_tests>/platforms"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${Qt6_DIR}/../../Qt6/plugins/platforms/qminimal.dll"
                "$<TARGET_FILE_DIR:fls_contour_figure_tests>/platforms/qminimal.dll")
    endif()
    add_test(NAME contour_figure COMMAND fls_contour_figure_tests)

    add_executable(fls_guide_preprocess_metadata_tests
        tools/tests/guide_preprocess_metadata/main.cpp
    )
    target_link_libraries(fls_guide_preprocess_metadata_tests PRIVATE
        fls_core
        Qt6::Core
    )
    add_test(NAME guide_preprocess_metadata COMMAND fls_guide_preprocess_metadata_tests)

    add_executable(fls_svg_guide_image_tests
        tools/tests/svg_guide_image/main.cpp
        src/gui/fill/svg_vector_objects.cpp
        src/gui/fill/svg_vector_objects.h
        src/gui/widgets/image_io.cpp
        src/gui/widgets/image_io.h
    )
    target_include_directories(fls_svg_guide_image_tests PRIVATE
        src/core
        src/gui/fill
        src/gui/widgets
    )
    target_link_libraries(fls_svg_guide_image_tests PRIVATE
        Qt6::Core
        Qt6::Gui
        Qt6::Svg
    )
    if(WIN32)
        target_link_libraries(fls_svg_guide_image_tests PRIVATE windowscodecs ole32)
    endif()
    add_test(NAME svg_guide_image COMMAND fls_svg_guide_image_tests)

    add_executable(fls_image_preprocessor_tests
        tools/tests/image_preprocessor/main.cpp
        src/gui/widgets/image_preprocessor.cpp
    )
    target_include_directories(fls_image_preprocessor_tests PRIVATE
        src/gui/widgets
    )
    target_link_libraries(fls_image_preprocessor_tests PRIVATE
        Qt6::Core
        Qt6::Gui
    )
    add_test(NAME image_preprocessor COMMAND fls_image_preprocessor_tests)

    add_executable(fls_region_pen_conversion_tests
        tools/tests/region_pen_conversion/main.cpp
        src/gui/fill/bucket_fill.cpp
        src/gui/fill/lining_fill.cpp
        src/gui/fill/cubic_contour.cpp
        src/gui/fill/pen_fill.cpp
        src/gui/fill/polygon_mesh.cpp
        src/gui/fill/region_extract.cpp
        src/gui/fill/region_fill.cpp
        src/gui/fill/region_fill_batch.cpp
        src/gui/fill/region_layer_plan.cpp
        src/gui/fill/svg_vector_objects.cpp
        src/gui/widgets/shape_geometry_store.cpp
    )
    target_include_directories(fls_region_pen_conversion_tests PRIVATE
        src/core
        src/gui/canvas
        src/gui/fill
        src/gui/widgets
    )
    target_link_libraries(fls_region_pen_conversion_tests PRIVATE
        Qt6::Core
        Qt6::Gui
        Qt6::Svg
        ZLIB::ZLIB
        potrace
    )
    add_test(NAME region_pen_conversion COMMAND fls_region_pen_conversion_tests)

    add_executable(fls_cubic_contour_tests
        src/gui/fill/svg_vector_objects.cpp
        src/gui/fill/polygon_mesh.cpp
        tools/tests/cubic_contour/main.cpp
        src/gui/fill/cubic_contour.cpp
        src/gui/fill/bucket_fill.cpp
        src/gui/fill/pen_fill.cpp
        src/gui/widgets/shape_geometry_store.cpp
    )
    target_include_directories(fls_cubic_contour_tests PRIVATE src/core src/gui/fill src/gui/widgets)
    target_compile_definitions(fls_cubic_contour_tests PRIVATE FLS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(fls_cubic_contour_tests PRIVATE Qt6::Core Qt6::Gui Qt6::Svg ZLIB::ZLIB)
    add_test(NAME cubic_contour COMMAND fls_cubic_contour_tests)

else()
    add_custom_target(fls_remove_disabled_tests ALL
        COMMAND "${CMAKE_COMMAND}" -E rm -f
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_vinyl_framing_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_livery_logo_encoder_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_wgs_save_reader_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_wgs_save_writer_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_game_export_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_positional_paint_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_zip_extract_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_livery_mask_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_car_unwrap_cache_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_paint_controls_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_paint_finish_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_swatchbin_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_game_roundtrip_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_export_target_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_guide_preprocess_metadata_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_image_preprocessor_tests${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_region_pen_conversion_tests${CMAKE_EXECUTABLE_SUFFIX}"
        COMMENT "Removing disabled tests from release output"
    )
endif()

set(FLS_GUI_ASSETS
    ComboArrowDark.png
    ComboArrowLight.png
    ComboArrowMuted.png
    CompVisibility.xpm
    Cursor.xpm
    CursorClosedHand.xpm
    CursorOpenHand.xpm
    CursorPipette.xpm
    MenuCopy.xpm
    MenuCut.xpm
    MenuDelete.xpm
    MenuExit.xpm
    MenuExportFlat.xpm
    MenuFoldAllGroups.xpm
    MenuGroup.xpm
    MenuNewProject.xpm
    ImportCar.xpm
    ImportGuide.xpm
    MenuOpenCGroup.xpm
    MenuOpenFolder.xpm
    MenuPaste.xpm
    MenuRevert.xpm
    MenuUngroupFlat.xpm
    PropertyColor.xpm
    PropertyDebug.xpm
    PropertyInvisible.xpm
    PropertyLocked.xpm
    PropertyMask.xpm
    PropertyName.xpm
    PropertyShapeID.xpm
    PropertyUnlocked.xpm
    PropertyVisible.xpm
    PropertyXY.xpm
    ShapeBrowserFavOff.xpm
    ShapeBrowserFavOn.xpm
    ShapeBrowserSearch.xpm
    ToolbarMarquee.xpm
    ToolbarMove.xpm
    ToolbarPen.xpm
    ToolbarRotate.xpm
    ToolbarScale.xpm
    ToolbarSelect.xpm
    ToolbarSkew.xpm
    ToolOpacity.xpm
    ToolLining.xpm
    ToolPipette.xpm
    ToolBucket.xpm
    ToolRotateE.xpm
    ToolRotateN.xpm
    ToolRotateNE.xpm
    ToolRotateNW.xpm
    ToolRotateS.xpm
    ToolRotateSE.xpm
    ToolRotateSW.xpm
    ToolRotateW.xpm
    ToolScaleNESW.xpm
    ToolScaleNWSE.xpm
    ToolScaleX.xpm
    ToolScaleY.xpm
    ToolTransformSkew.xpm
    ViewGrid.xpm
    ViewList.xpm
    WidgetBuffer.xpm
    WidgetLayers.xpm
    WidgetProject.xpm
    WidgetProperties.xpm
    WidgetShapesBrowser.xpm
)

set(FLS_GUI_ASSET_FILES
    compact_fit_shapes.json
    lining_shapes.json
    settings_tips.json
    themes.json
    vector/shape_geometry.json.gz
    vector/shape_catalogues.json
    vector/shape_names.json
    raster/decal_textures.bin
    raster/logo_names.json
    raster/MissingTexture.png
    cars/car_ids.json
    cars/fm2_livery_frames.json
    cars/part_names.json
    cars/rim_ids.json
    cars/wheel_sizes.json
    cars/paint_colors.json
)
foreach(asset_name IN LISTS FLS_GUI_ASSETS)
    list(APPEND FLS_GUI_ASSET_FILES "icons/${asset_name}")
endforeach()
set(FLS_GUI_ASSET_MANIFEST "${CMAKE_CURRENT_BINARY_DIR}/gui_assets_manifest.cmake")
file(GENERATE OUTPUT "${FLS_GUI_ASSET_MANIFEST}"
    CONTENT "set(FLS_GUI_ASSET_FILES \"${FLS_GUI_ASSET_FILES}\")\n")

add_custom_command(TARGET ${FORZA_LIVERY_STUDIO_TARGET} POST_BUILD
    COMMAND "${CMAKE_COMMAND}"
        "-DFLS_ASSET_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "-DFLS_ASSET_DESTINATION=$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/assets"
        "-DFLS_ASSET_MANIFEST=${FLS_GUI_ASSET_MANIFEST}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/deploy_gui_assets.cmake"
    COMMENT "Deploying used GUI assets"
    VERBATIM
)

set(FLS_USER_DOCUMENTATION
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/MANUAL.md"
    "${CMAKE_CURRENT_SOURCE_DIR}/docs/BASICS.html"
)
add_custom_command(TARGET ${FORZA_LIVERY_STUDIO_TARGET} POST_BUILD
    COMMAND "$<$<CONFIG:Release>:${CMAKE_COMMAND};-E;copy_if_different;${FLS_USER_DOCUMENTATION};$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>>"
    COMMENT "Deploying user documentation"
    COMMAND_EXPAND_LISTS
    VERBATIM
)

if(NOT FLS_BUILD_HELPER_TOOLS)
    add_custom_command(TARGET ${FORZA_LIVERY_STUDIO_TARGET} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E rm -f
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_livery_compare.exe"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_model_dump.exe"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_pack_decals.exe"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_pack_xbox360_shapes${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_fit_shape_remappings${CMAKE_EXECUTABLE_SUFFIX}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_finish_dump.exe"
        COMMENT "Removing disabled helper tools from release output"
    )
elseif(NOT FLS_BUILD_LIVERY_COMPARE)
    add_custom_command(TARGET ${FORZA_LIVERY_STUDIO_TARGET} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E rm -f
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/fls_livery_compare.exe"
        COMMENT "Removing disabled livery compare helper from release output"
    )
endif()

if(WIN32)
    enable_language(RC)
    set(FLS_APPLICATION_LIGHT_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/system/icons/application-light.ico")
    set(FLS_APPLICATION_DARK_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/system/icons/application-dark.ico")
    set(FLS_PROJECT_LIGHT_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/system/icons/project-light.ico")
    set(FLS_PROJECT_DARK_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/system/icons/project-dark.ico")
    set(FLS_WINDOWS_RESOURCES "${CMAKE_CURRENT_BINARY_DIR}/windows_resources.rc")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/src/gui/app/windows_resources.rc.in"
        "${FLS_WINDOWS_RESOURCES}"
        @ONLY
    )
    set_property(SOURCE "${FLS_WINDOWS_RESOURCES}" APPEND PROPERTY OBJECT_DEPENDS
        "${FLS_APPLICATION_LIGHT_ICON}"
        "${FLS_APPLICATION_DARK_ICON}"
        "${FLS_PROJECT_LIGHT_ICON}"
        "${FLS_PROJECT_DARK_ICON}"
    )
    target_sources(${FORZA_LIVERY_STUDIO_TARGET} PRIVATE "${FLS_WINDOWS_RESOURCES}")
    target_link_libraries(fls_editor_ui PUBLIC windowscodecs ole32 shell32 gdi32 advapi32 dwmapi)
    add_custom_command(TARGET ${FORZA_LIVERY_STUDIO_TARGET} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/platforms"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${Qt6_DIR}/../../Qt6/plugins/platforms/qwindows.dll"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/platforms/qwindows.dll"
        COMMENT "Deploying Qt platform plugin for ${FORZA_LIVERY_STUDIO_TARGET}"
    )
    add_custom_command(TARGET ${FORZA_LIVERY_STUDIO_TARGET} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E rm -f
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/imageformats/qico.dll"
        COMMENT "Removing redundant Qt ICO imageformat plugin"
    )
    set(QT_WEBP_PLUGIN "${Qt6_DIR}/../../Qt6/plugins/imageformats/qwebp.dll")
    if(NOT EXISTS "${QT_WEBP_PLUGIN}")
        message(FATAL_ERROR "Qt WebP imageformat plugin was not found. Install qtimageformats with the webp feature, e.g. vcpkg install qtimageformats[webp]:x64-windows")
    endif()
    add_custom_command(TARGET ${FORZA_LIVERY_STUDIO_TARGET} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/imageformats"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${QT_WEBP_PLUGIN}"
            "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>/imageformats/qwebp.dll"
        COMMENT "Deploying Qt WEBP imageformat plugin"
    )
    set(QT_WEBP_RUNTIME_DLLS)
    foreach(webp_dll IN ITEMS libwebp.dll libwebpdecoder.dll libwebpdemux.dll libwebpmux.dll libsharpyuv.dll)
        if(EXISTS "${Qt6_DIR}/../../bin/${webp_dll}")
            list(APPEND QT_WEBP_RUNTIME_DLLS "${Qt6_DIR}/../../bin/${webp_dll}")
        endif()
    endforeach()
    if(QT_WEBP_RUNTIME_DLLS)
        add_custom_command(TARGET ${FORZA_LIVERY_STUDIO_TARGET} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                ${QT_WEBP_RUNTIME_DLLS}
                "$<TARGET_FILE_DIR:${FORZA_LIVERY_STUDIO_TARGET}>"
            COMMENT "Deploying Qt WEBP runtime dependencies"
        )
    endif()
endif()
