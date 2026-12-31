load("@prelude//cfg/modifier:cfg_constructor.bzl", "cfg_constructor_post_constraint_analysis", "cfg_constructor_pre_constraint_analysis")
load("@prelude//cfg/modifier:common.bzl", "MODIFIER_METADATA_KEY")

def configure():
    if get_cell_name() != get_root_cell_name():
        return
    native.set_cfg_constructor(
        stage0 = cfg_constructor_pre_constraint_analysis,
        stage1 = cfg_constructor_post_constraint_analysis,
        key = MODIFIER_METADATA_KEY,
        aliases = struct(
            release = ["toolchains//:optimization[speed]", "toolchains//:debug_info[none]", "toolchains//:assertions[off]"],
            asan = "toolchains//:sanitizer[address]",
            ubsan = "toolchains//:ubsan[on]",
            no_exceptions = "toolchains//:exceptions[off]",
        ),
        extra_data = struct(),
    )
