# The suite is built against the driver itself, and against the driver managers
# that are given with -DUNIXODBC_DIR=prefix and -DIODBC_DIR=prefix.
find_package(OpenSSL REQUIRED)
set(names escapes handles connect types objects conversions parameters late_data large arrays transactions
  sql_transactions sql_end_tran all_or_nothing catalog functions statements lost tls)

function(add_suite target)
  add_executable(${target} test_driver.c player.c)
  target_compile_definitions(${target} PRIVATE RECORDINGS="${CMAKE_CURRENT_SOURCE_DIR}/recordings")
  target_link_libraries(${target} PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
  if(MSVC)
    target_sources(${target} PRIVATE utf8.manifest)
    target_compile_options(${target} PRIVATE /utf-8 /W3)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
    set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
    target_link_libraries(${target} PRIVATE ws2_32 crypt32)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra)
  endif()
  foreach(name ${names})
    add_test(NAME ${target}.${name} COMMAND ${target} ${name})
    set_tests_properties(${target}.${name} PROPERTIES TIMEOUT 60)
  endforeach()
endfunction()

add_suite(test_driver)
target_link_libraries(test_driver PRIVATE fourdodbc)
if(WIN32) # finds the DLL next to it
  add_custom_command(TARGET test_driver POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:fourdodbc> $<TARGET_FILE_DIR:test_driver>)
else()
  target_include_directories(test_driver SYSTEM PRIVATE ${ODBC_INCLUDE_DIR})
endif()

function(add_manager_suite target prefix library)
  add_suite(${target})
  target_compile_definitions(${target} PRIVATE VIA_MANAGER)
  # not SYSTEM: on Intel Macs unixODBC's headers are in a folder that every compiler searches
  target_include_directories(${target} BEFORE PRIVATE ${prefix}/include)
  find_library(${target}_library ${library} PATHS ${prefix}/lib ${prefix}/lib64 ${prefix}/lib/${CMAKE_LIBRARY_ARCHITECTURE} NO_DEFAULT_PATH REQUIRED)
  target_link_libraries(${target} PRIVATE ${${target}_library})
  add_dependencies(${target} fourdodbc)
  foreach(name ${names})
    set_property(TEST ${target}.${name} APPEND PROPERTY ENVIRONMENT "FOURD_ODBC_DRIVER=$<TARGET_FILE:fourdodbc>")
  endforeach()
endfunction()

if(UNIXODBC_DIR)
  add_manager_suite(test_unixodbc ${UNIXODBC_DIR} odbc)
endif()
if(IODBC_DIR)
  add_manager_suite(test_iodbc ${IODBC_DIR} iodbc)
  target_compile_definitions(test_iodbc PRIVATE VIA_IODBC)
endif()

# Windows has one driver manager, and it wants the driver to be installed:
# packaging/install.ps1.
if(WIN32 AND FOURD_ODBC_TEST_ODBC32)
  add_suite(test_odbc32)
  target_compile_definitions(test_odbc32 PRIVATE VIA_MANAGER VIA_ODBC32)
  target_link_libraries(test_odbc32 PRIVATE odbc32)
  foreach(name ${names})
    set_property(TEST test_odbc32.${name} APPEND PROPERTY ENVIRONMENT "FOURD_ODBC_DRIVER={4D (fourd-odbc)}")
  endforeach()
  # it does not pass SQLEndTran on in auto-commit mode
  set_tests_properties(test_odbc32.sql_end_tran PROPERTIES DISABLED TRUE)
endif()

add_executable(play play.c player.c)
target_link_libraries(play PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
if(MSVC)
  target_compile_options(play PRIVATE /utf-8 /W3)
  target_compile_definitions(play PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
  set_property(TARGET play PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
  target_link_libraries(play PRIVATE ws2_32 crypt32)
endif()
