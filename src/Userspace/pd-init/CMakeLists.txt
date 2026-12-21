add_darwin_executable(pd-init MACOSX_VERSION_MIN 26.5)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(PD_INIT_ASM_SOURCES
        entry.arm64.S
        syscalls.arm64.S
    )
else()
    set(PD_INIT_ASM_SOURCES
        entry.S
        syscalls.S
    )
endif()

target_sources(pd-init PRIVATE
    ${PD_INIT_ASM_SOURCES}
    main.c
)

target_compile_options(pd-init PRIVATE
    -ffreestanding
    -fno-builtin
    -fno-stack-protector
    -fno-exceptions
    -fno-unwind-tables
    -fno-asynchronous-unwind-tables
)

target_link_options(pd-init PRIVATE
    -nostdlib
    -Wl,-static
    -Wl,-e,_pd_start
)

install(TARGETS pd-init DESTINATION sbin COMPONENT BaseSystem)
