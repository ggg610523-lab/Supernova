# Widget gallery: a Mayonnaise sheet listing the desktop widget kinds with a
# live preview, from which a widget is dragged onto the wallpaper.
add_executable(widget-gallery main.cpp)
target_compile_features(widget-gallery PRIVATE cxx_std_20)
target_compile_definitions(widget-gallery PRIVATE MAYO_DESKTOP_ID="widget-gallery")
target_compile_options(widget-gallery PRIVATE -Wall -Wextra -Wno-unused-parameter)
# SDL3 is Mayonnaise's platform layer; the gallery uses it directly for the
# global pointer state during a drag out of the window.
find_package(SDL3 REQUIRED CONFIG)
target_link_libraries(widget-gallery PRIVATE mayonnaise::mayonnaise SDL3::SDL3)

install(TARGETS widget-gallery RUNTIME DESTINATION bin COMPONENT widget-gallery)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/widget-gallery.desktop
        DESTINATION share/applications COMPONENT widget-gallery)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/widget-gallery.svg
        DESTINATION share/icons/hicolor/scalable/apps COMPONENT widget-gallery)
