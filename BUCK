load("@rules_cppm//:defs.bzl", "cxx_module")

cxx_module(
    name = "mbytes",
    srcs = ["src/mbytes.cppm", "src/buffer.cc", "src/chain.cc", "src/pool.cc"],
    tests = ["//tests:check"],
    visibility = ["PUBLIC"],
)

cxx_module(
    name = "posix",
    module = "mbytes.posix",
    srcs = ["src/posix.cppm"],
    exported_deps = [":mbytes"],
    tests = ["//tests:posix"],
    visibility = ["PUBLIC"],
)
