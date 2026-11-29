# File Explorer uses Mayonnaise and the Finder example's file-system layer (listings, operations,
# thumbnails), restyled as a Windows 11 file manager. Reversal icon-theme art is rasterised with
# librsvg when it is available; without it icons fall back to painted documents.
add_executable(explorer
  main.cpp
  addressbar.cpp
  navpane.cpp
  icons.cpp
  palette.cpp
  icon_theme.cpp
  browser.cpp
  file_icons.cpp
  file_model.cpp
  file_ops.cpp
  panels.cpp
  preview_cache.cpp
  views.cpp
)
target_include_directories(explorer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(explorer PRIVATE cxx_std_20)
target_compile_definitions(explorer PRIVATE MAYO_DESKTOP_ID="org.supernova.Files")
target_compile_options(explorer PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(explorer PRIVATE mayonnaise::mayonnaise)

pkg_check_modules(EXPLORER_RSVG IMPORTED_TARGET librsvg-2.0 cairo)
if(EXPLORER_RSVG_FOUND)
  target_compile_definitions(explorer PRIVATE EXPLORER_HAVE_RSVG)
  target_link_libraries(explorer PRIVATE PkgConfig::EXPLORER_RSVG)
endif()

install(TARGETS explorer RUNTIME DESTINATION bin COMPONENT explorer)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/org.supernova.Files.desktop
        DESTINATION share/applications COMPONENT explorer)
# The icon answers to both the desktop id and the WM_CLASS instance ("explorer"), because the
# taskbar looks running windows up by their class, while launchers use the .desktop Icon name.
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/org.supernova.Files.svg
        DESTINATION share/icons/hicolor/scalable/apps COMPONENT explorer)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/org.supernova.Files.svg
        DESTINATION share/icons/hicolor/scalable/apps RENAME explorer.svg COMPONENT explorer)
