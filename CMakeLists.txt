cmake_minimum_required(VERSION 3.15)
project(DPSQLStudio LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ============================================================
#  Oracle Instant Client SDK location (your machine's paths).
# ============================================================
set(OCI_SDK "" CACHE PATH "Oracle Instant Client SDK directory")
set(OCI_LIB "${OCI_SDK}/lib/msvc" CACHE PATH "Oracle OCI import library directory")
if(NOT EXISTS "${OCI_SDK}/include/oci.h" OR NOT EXISTS "${OCI_LIB}/oci.lib")
    message(FATAL_ERROR "Set OCI_SDK and OCI_LIB to the x64 Oracle Instant Client SDK paths.")
endif()

add_executable(DPSQLStudio WIN32
    main.cpp
    DbOci.cpp
    DragDrop.cpp
    Formatters.cpp
    app.rc
)

target_include_directories(DPSQLStudio PRIVATE "${OCI_SDK}/include")
target_link_directories(DPSQLStudio PRIVATE "${OCI_LIB}")
# user32/gdi32/comctl32: GUI; ole32/oleaut32/uuid/shell32: OLE drag-and-drop; oci: Oracle
target_link_libraries(DPSQLStudio PRIVATE
    user32 gdi32 comctl32 comdlg32 uxtheme gdiplus
    ole32 oleaut32 uuid shell32 crypt32
    oci)

if(MSVC)
    set_property(TARGET DPSQLStudio PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    # Delay-load Oracle's oci.dll so DPSQLStudio.exe starts WITHOUT Instant
    # Client present. oci.dll is loaded only on the first connect attempt, after
    # the app has put the user's Instant Client folder on the DLL search path.
    # (Option B: Oracle Instant Client is a user-installed prerequisite, never
    # bundled - so nothing third-party ships inside this tool.)
    target_link_options(DPSQLStudio PRIVATE "/DELAYLOAD:oci.dll")
    target_link_libraries(DPSQLStudio PRIVATE delayimp)
    # The application manifest is embedded via app.rc (RT_MANIFEST), so tell the
    # linker NOT to generate/embed its own - otherwise the two would conflict.
    target_link_options(DPSQLStudio PRIVATE "/MANIFEST:NO")
endif()
