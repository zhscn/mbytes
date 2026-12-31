"""Expose test programs only when mbytes owns the workspace."""

def module_test(name, src, dep = "//:mbytes", binary = None):
    if get_cell_name() != get_root_cell_name():
        return
    runner = binary or name + "_runner"
    native.cxx_module_binary(name = runner, srcs = [src], deps = [dep])
    native.sh_test(name = name, test = ":" + runner, visibility = ["//:"])
