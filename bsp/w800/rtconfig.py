import os

# toolchains options
ARCH        = 'c-sky'
CPU         = 'ck804ef'
CROSS_TOOL  = 'gcc'

if os.getenv('RTT_CC'):
    CROSS_TOOL = os.getenv('RTT_CC')

if CROSS_TOOL == 'gcc':
    PLATFORM    = 'gcc'
    # Default to the local C-SKY toolchain used by the homelab. Override it
    # with RTT_EXEC_PATH or by passing --exec-path to scons.
    EXEC_PATH   = os.path.join(os.path.expanduser('~'), 'homelab', 'tmp', 'csky-tools', 'bin')
else:
    print('Please make sure your toolchains is GNU GCC!')
    exit(0)

if os.getenv('RTT_EXEC_PATH'):
    EXEC_PATH = os.getenv('RTT_EXEC_PATH')

BUILD = 'release'

if PLATFORM == 'gcc':
    PREFIX  = 'csky-elfabiv2-'
    CC      = PREFIX + 'gcc'
    CXX     = PREFIX + 'g++'
    AS      = PREFIX + 'gcc'
    AR      = PREFIX + 'ar'
    LINK    = PREFIX + 'gcc'
    TARGET_EXT = 'elf'
    SIZE    = PREFIX + 'size'
    OBJDUMP = PREFIX + 'objdump'
    OBJCPY  = PREFIX + 'objcopy'
    STRIP   = PREFIX + 'strip'

    DEVICE = ' -mcpu=ck804ef -mhard-float'
    AFLAGS = ' -c' + DEVICE + ' -Wa,--gdwarf2 '
    LFLAGS = DEVICE + ' -nostartfiles -Wl,--gc-sections,-zmax-page-size=1024 -Wl,-T gcc_csky.ld -Wl,-Map=rtthread.map,--cref'
    CPATH  = ''
    LPATH  = ''
    if BUILD == 'debug':
        CFLAGS = AFLAGS + ' -O0 -gdwarf-2'
    else:
        CFLAGS = AFLAGS + ' -Os -gdwarf-2'

DUMP_ACTION = OBJDUMP + ' -D -S $TARGET'
POST_ACTION = OBJCPY + ' -O binary $TARGET rtthread.bin' + '\n' + SIZE + ' $TARGET \n'
