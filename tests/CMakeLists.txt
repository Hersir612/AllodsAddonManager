find_package(Qt6 REQUIRED COMPONENTS Test)

# Each tst_*.cpp is a self-contained QtTest executable linking the core library.
function(aam_test name)
    qt_add_executable(${name} ${name}.cpp)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${name} PRIVATE aam_core aam_qt_strict aam_warnings Qt6::Test)
    add_test(NAME ${name} COMMAND ${name})
    # Headless everywhere: the widget tests need no display, and none of the
    # others may open one by accident.
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    # A suite that runs no test function still "passes": QtTest then reports
    # exactly its own initTestCase and cleanupTestCase. That is what a lost
    # `private slots:` looks like, so it is a failure here.
    set_tests_properties(${name} PROPERTIES FAIL_REGULAR_EXPRESSION "Totals: 2 passed, 0 failed")
endfunction()

aam_test(tst_version)
aam_test(tst_parser)
aam_test(tst_archive)
aam_test(tst_providers)
aam_test(tst_update)
aam_test(tst_scanner)
aam_test(tst_pathdetector)
aam_test(tst_model)
aam_test(tst_match)
aam_test(tst_backup)
aam_test(tst_remote)
aam_test(tst_installer)
aam_test(tst_foldername)
aam_test(tst_netclient)
aam_test(tst_catalog)
aam_test(tst_ui)
aam_test(tst_database)
