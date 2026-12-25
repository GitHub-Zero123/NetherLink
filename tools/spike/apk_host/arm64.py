"""The register/permission subset used by the host, numbered like Unicorn 2.1.4.

Import the optional multi-architecture engine only when selected. The Dynarmic
distribution needs neither its Python package nor its DLL.
"""

UC_PROT_READ, UC_PROT_WRITE, UC_PROT_EXEC = 1, 2, 4
UC_ARM64_REG_FP = 1
UC_ARM64_REG_LR = 2
UC_ARM64_REG_SP = 4
UC_ARM64_REG_D0 = 40
UC_ARM64_REG_S0 = 136
UC_ARM64_REG_S1 = 137
UC_ARM64_REG_X0 = 199
UC_ARM64_REG_PC = 260
UC_ARM64_REG_TPIDR_EL0 = 262

errors = (RuntimeError,)


def unicorn_cpu():
    global errors
    from unicorn import UC_ARCH_ARM64, UC_MODE_ARM, Uc, UcError

    errors = (RuntimeError, UcError)
    return Uc(UC_ARCH_ARM64, UC_MODE_ARM)
