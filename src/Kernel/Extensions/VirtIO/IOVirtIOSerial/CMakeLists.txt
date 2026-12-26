add_kext_bundle(IOVirtIOSerial.kext INFO_PLIST Info.plist KERNEL_PRIVATE
    BUNDLE_IDENTIFIER org.puredarwin.driver.IOVirtIOSerial BUNDLE_VERSION 1.0.0)
set_property(TARGET IOVirtIOSerial.kext PROPERTY OUTPUT_NAME IOVirtIOSerial)
target_sources(IOVirtIOSerial.kext PRIVATE IOVirtIOSerial.cpp)
target_include_directories(IOVirtIOSerial.kext PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../IOVirtIOFamily
    ${CMAKE_CURRENT_SOURCE_DIR}/../../Platform/IOPCIFamily/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../xnu/EXTERNAL_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../xnu/bsd)
target_link_libraries(IOVirtIOSerial.kext PRIVATE xnu_kernel_private_headers)
target_compile_definitions(IOVirtIOSerial.kext PRIVATE __PRIVATE_SPI__)
target_compile_options(IOVirtIOSerial.kext PRIVATE
    -Wno-sign-conversion -Wno-implicit-int-conversion -Wno-shorten-64-to-32
    -Wno-unused-variable -Wno-unused-function -Wno-cast-qual)
set_property(TARGET IOVirtIOSerial.kext PROPERTY CXX_STANDARD 14)
add_dependencies(IOVirtIOSerial.kext IOVirtIOFamily.kext)
install(TARGETS IOVirtIOSerial.kext DESTINATION System/Library/Extensions COMPONENT BaseSystem)
