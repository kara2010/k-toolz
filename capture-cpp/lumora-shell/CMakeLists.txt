cmake_minimum_required(VERSION 3.20)
project(lumora_shell CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# WIN32 = GUI-Subsystem (kein Konsolenfenster)
# app.manifest: Common-Controls v6 (sonst klassische Win95-Dialoge) + DPI PerMonitorV2; CMake bettet
# .manifest-Quellen beim MSVC-Link automatisch per mt.exe ein.
add_executable(lumora_shell WIN32 main.cpp app.rc app.manifest
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/ViGEmClient/src/ViGEmClient.cpp")
target_compile_definitions(lumora_shell PRIVATE UNICODE _UNICODE)
# Ausgabedatei k-toolz.exe (Task-Manager, Firewall, Aufgabenplanung zeigen den Dateinamen)
set_target_properties(lumora_shell PROPERTIES OUTPUT_NAME "k-toolz")
# Quelle + narrow-Literale als UTF-8 (nur CXX, nicht die .rc). Ohne das interpretiert
# MSVC direkte UTF-8-Zeichen in WIDE-Literalen (z.B. L"• ...") als CP1252 -> Kauderwelsch.
target_compile_options(lumora_shell PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
# /bigobj: main.cpp ueberschritt mit der Stream-Verschluesselung (15.12.2026) die Abschnittsgrenze (C1128).
target_compile_options(lumora_shell PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/bigobj>)
# C4834 (verworfene [[nodiscard]]-Rueckgabe, z. B. fadenStart ohne .detach()) = Baufehler.
target_compile_options(lumora_shell PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/we4834>)
target_include_directories(lumora_shell PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/webview2/build/native/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/json"
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/ViGEmClient/include")
target_link_libraries(lumora_shell PRIVATE user32 gdi32 shell32 ole32 advapi32 version shlwapi
  setupapi hid dwmapi
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/webview2/build/native/x64/WebView2LoaderStatic.lib")
