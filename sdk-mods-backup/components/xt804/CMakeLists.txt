if(${CONFIG_CHIP_W80X})
    list(APPEND ADD_INCLUDE "include"
                            "include/csi_core"
                            #"include/csi_dsp"
                            )

    list(APPEND ADD_SRCS  "src/isr.c"
                          "src/cpu_init.c"
                          "src/libc_port.c"
                          "src/trap_c.c"
                          "src/startup.S"
                          "src/vectors.S"
                          )

    # libcsi_math/libcsi_dsp2_nn 不再链接（2026-12-09 temp_rtt）：
    # whole-archive 强拉会带出 soft-float f64 成员（FPU ABI 冲突 + 拉 crt0）
    # 和悬空引用成员（csi_radix4_butterfly_q15 等库内无定义）。RT-Thread
    # Nano 实验版完全不用 DSP 数学。需要时改回。
    #list(APPEND ADD_STATIC_LIB "${SDK_PATH}/components/wm_soc/${CONFIG_CHIP_FAMILY_NAME}/lib/libcsi_math.a"
    #                           "${SDK_PATH}/components/wm_soc/${CONFIG_CHIP_FAMILY_NAME}/lib/libcsi_dsp2_nn.a"
    #                           )

    register_component()
endif()
