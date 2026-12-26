# Lockscreen Studio Sidebar: the Mayonnaise right-hand sidebar used by the lock
# screen's Customize button. It edits the shared lockscreen config live.
add_executable(lockscreen-sidebar
  main.cpp
  ../../src/wm/lockconfig.cpp
  ../../src/wm/imageload.cpp
)
target_compile_features(lockscreen-sidebar PRIVATE cxx_std_20)
target_compile_definitions(lockscreen-sidebar PRIVATE MAYO_DESKTOP_ID="lockscreen-sidebar" WIN11WM_IMAGELOAD_STATIC)
target_compile_options(lockscreen-sidebar PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_include_directories(lockscreen-sidebar PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src/wm)
find_package(SDL3 REQUIRED CONFIG)
target_link_libraries(lockscreen-sidebar PRIVATE mayonnaise::mayonnaise SDL3::SDL3)

install(TARGETS lockscreen-sidebar RUNTIME DESTINATION bin COMPONENT lockscreen-sidebar)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/lockscreen-sidebar.desktop
        DESTINATION share/applications COMPONENT lockscreen-sidebar)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/lockscreen-sidebar.svg
        DESTINATION share/icons/hicolor/scalable/apps/lockscreen-sidebar.svg COMPONENT lockscreen-sidebar)
