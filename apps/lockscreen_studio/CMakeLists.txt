# Lockscreen Studio: a Mayonnaise app for the lock screen's wallpaper, clock,
# widgets and effects. It writes the shared lockscreen config directly.
add_executable(lockscreen-studio
  main.cpp
  ../../src/wm/lockconfig.cpp
  ../../src/wm/imageload.cpp
)
target_compile_features(lockscreen-studio PRIVATE cxx_std_20)
target_compile_definitions(lockscreen-studio PRIVATE MAYO_DESKTOP_ID="lockscreen-studio" WIN11WM_IMAGELOAD_STATIC)
target_compile_options(lockscreen-studio PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_include_directories(lockscreen-studio PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src/wm)
find_package(SDL3 REQUIRED CONFIG)
target_link_libraries(lockscreen-studio PRIVATE mayonnaise::mayonnaise SDL3::SDL3)

install(TARGETS lockscreen-studio RUNTIME DESTINATION bin COMPONENT lockscreen-studio)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/lockscreen-studio.desktop
        DESTINATION share/applications COMPONENT lockscreen-studio)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/lockscreen-studio.svg
        DESTINATION share/icons/hicolor/scalable/apps COMPONENT lockscreen-studio)
