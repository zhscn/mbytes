cxx_module(
    name = "mbytes",
    srcs = [
        "src/mbytes.cppm",
        "src/protocol.cppm",
        "src/buffer.cc",
        "src/chain.cc",
        "src/pool.cc",
    ],
    tests = ["//tests:allocation", "//tests:check", "//tests:protocol"] if get_cell_name() == get_root_cell_name() else [],
    visibility = ["PUBLIC"],
)

cxx_module(
    name = "posix",
    module = "mbytes.posix",
    srcs = ["src/posix.cppm"],
    exported_deps = [":mbytes"],
    tests = ["//tests:posix"] if get_cell_name() == get_root_cell_name() else [],
    visibility = ["PUBLIC"],
)
