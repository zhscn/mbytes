cxx_module(
    name = "mbytes",
    srcs = [
        "src/buffer.cc",
        "src/buffer.cppm",
        "src/chain.cc",
        "src/chain.cppm",
        "src/mbytes.cppm",
        "src/pool.cc",
        "src/protocol.cppm",
        "src/span.cppm",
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
