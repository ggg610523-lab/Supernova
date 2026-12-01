# Notification Tester: a tiny Mayonnaise app that posts a real
# org.freedesktop.Notifications message, so the shell's iOS banner can be
# exercised without a chat client or a browser.
add_executable(notify-test main.cpp)
target_compile_features(notify-test PRIVATE cxx_std_20)
target_compile_definitions(notify-test PRIVATE MAYO_DESKTOP_ID="notify-test")
target_compile_options(notify-test PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(notify-test PRIVATE mayonnaise::mayonnaise PkgConfig::DBUS)

install(TARGETS notify-test RUNTIME DESTINATION bin COMPONENT notify-test)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/notify-test.desktop
        DESTINATION share/applications COMPONENT notify-test)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/data/notify-test.svg
        DESTINATION share/icons/hicolor/scalable/apps COMPONENT notify-test)
