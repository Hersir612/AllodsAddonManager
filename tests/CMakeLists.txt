find_package(Qt6 REQUIRED COMPONENTS Test)

# Each tst_*.cpp is a self-contained QtTest executable linking the core library.
function(aam_test name library)
    if(AAM_HEADLESS_TESTS_ONLY AND library STREQUAL "aam_ui")
        return()
    endif()
    qt_add_executable(${name} ${name}.cpp)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${name} PRIVATE ${library} aam_qt_strict aam_warnings Qt6::Test)
    add_test(NAME ${name} COMMAND ${name})
    # Headless everywhere: the widget tests need no display, and none of the
    # others may open one by accident.
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    # A suite that runs no test function still "passes": QtTest then reports
    # exactly its own initTestCase and cleanupTestCase. That is what a lost
    # `private slots:` looks like, so it is a failure here.
    set_tests_properties(${name} PROPERTIES FAIL_REGULAR_EXPRESSION "Totals: 2 passed, 0 failed")
endfunction()

aam_test(tst_version aam_domain)
aam_test(tst_parser aam_domain)
aam_test(tst_archive aam_domain)
aam_test(tst_providers aam_providers)
aam_test(tst_update aam_providers)
aam_test(tst_scanner aam_domain)
aam_test(tst_pathdetector aam_domain)
aam_test(tst_model aam_ui)
aam_test(tst_match aam_domain)
aam_test(tst_backup aam_domain)
aam_test(tst_remote aam_domain)
aam_test(tst_installer aam_domain)
aam_test(tst_foldername aam_domain)
aam_test(tst_netclient aam_domain)
aam_test(tst_catalog aam_ui)
aam_test(tst_ui aam_ui)
aam_test(tst_database aam_domain)
aam_test(tst_application aam_application)
aam_test(tst_installservice aam_application)
aam_test(tst_backup_application aam_application)

# Catch2 shares one QApplication. Native CTest and the Wine run use the same cases.
if(NOT AAM_HEADLESS_TESTS_ONLY)
    add_executable(alloder_checks
        catch/Main.cpp
        catch/AlloderClient.cpp
        catch/AlloderBatch.cpp
    )
    target_include_directories(alloder_checks PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(alloder_checks PRIVATE
        aam_ui aam_cli aam_qt_strict aam_warnings Catch2::Catch2)
    add_test(NAME alloder_checks COMMAND alloder_checks)
    set_tests_properties(alloder_checks PROPERTIES TIMEOUT 90 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
