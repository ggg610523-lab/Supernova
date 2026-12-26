#----------------------------------------------------------------
# Generated CMake target import file for configuration "Release".
#----------------------------------------------------------------

# Commands may need to know the format version.
set(CMAKE_IMPORT_FILE_VERSION 1)

# Import target "mayonnaise::mayonnaise" for configuration "Release"
set_property(TARGET mayonnaise::mayonnaise APPEND PROPERTY IMPORTED_CONFIGURATIONS RELEASE)
set_target_properties(mayonnaise::mayonnaise PROPERTIES
  IMPORTED_LINK_INTERFACE_LANGUAGES_RELEASE "CXX"
  IMPORTED_LOCATION_RELEASE "${_IMPORT_PREFIX}/lib64/libmayonnaise.a"
  )

list(APPEND _cmake_import_check_targets mayonnaise::mayonnaise )
list(APPEND _cmake_import_check_files_for_mayonnaise::mayonnaise "${_IMPORT_PREFIX}/lib64/libmayonnaise.a" )

# Import target "mayonnaise::mayonnaise_glad" for configuration "Release"
set_property(TARGET mayonnaise::mayonnaise_glad APPEND PROPERTY IMPORTED_CONFIGURATIONS RELEASE)
set_target_properties(mayonnaise::mayonnaise_glad PROPERTIES
  IMPORTED_LINK_INTERFACE_LANGUAGES_RELEASE "C"
  IMPORTED_LOCATION_RELEASE "${_IMPORT_PREFIX}/lib64/libmayonnaise_glad.a"
  )

list(APPEND _cmake_import_check_targets mayonnaise::mayonnaise_glad )
list(APPEND _cmake_import_check_files_for_mayonnaise::mayonnaise_glad "${_IMPORT_PREFIX}/lib64/libmayonnaise_glad.a" )

# Commands beyond this point should not need to know the version.
set(CMAKE_IMPORT_FILE_VERSION)
