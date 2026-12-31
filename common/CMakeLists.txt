target_sources(KERNEL.EXE PRIVATE
    init/kmain.c
    kernel/sched/thread.c kernel/sched/pthread.c kernel/time/clock.c
    kernel/user.c kernel/user_wait.c kernel/syscalls.c kernel/tty.c
    mm/pmm.c
    fs/fs.c fs/dirent_bridge.c fs/user_fd.c net/inet.c fs/iso9660/iso9660.c
    fs/dev/dev.c fs/dev/driver.c fs/proc/proc.c fs/exec.c fs/elf64.c fs/edos.c fs/linker.c
    net/ntp.c net/unix_stream.c
    security/account.c security/offline_hash.c security/pam.c)

# Source properties belong to the directory that created the executable.
set_source_files_properties(fs/fs.c security/account.c security/offline_hash.c
    TARGET_DIRECTORY KERNEL.EXE PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(kernel/time/clock.c net/ntp.c security/account.c
    kernel/user.c kernel/user_wait.c fs/proc/proc.c
    TARGET_DIRECTORY KERNEL.EXE PROPERTIES COMPILE_DEFINITIONS "${NEWLIB_CLOCK_FEATURES}")
