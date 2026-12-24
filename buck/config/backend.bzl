load(":clang.bzl", clang_constraints = "CONSTRAINTS", clang_aliases = "backend_aliases")
load(":gcc.bzl", gcc_constraints = "CONSTRAINTS", gcc_aliases = "backend_aliases")

COMPILER = read_root_config("mbytes", "compiler", "clang")
CONSTRAINTS = {"clang": clang_constraints, "gcc": gcc_constraints}[COMPILER]
backend_aliases = {"clang": clang_aliases, "gcc": gcc_aliases}[COMPILER]
