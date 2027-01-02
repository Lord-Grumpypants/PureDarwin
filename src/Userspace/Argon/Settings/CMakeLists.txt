# Build the SPICE clipboard agent; it consumes the generic named VirtIO port.
add_executable(spice-vdagent spice-vdagent.m)
set_source_files_properties(spice-vdagent.m PROPERTIES LANGUAGE OBJC)
target_compile_options(spice-vdagent PRIVATE -Wall -Wextra)
target_link_libraries(spice-vdagent PRIVATE "-framework Foundation" "-framework AppKit")
install(TARGETS spice-vdagent RUNTIME DESTINATION libexec)
