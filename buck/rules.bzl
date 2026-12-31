"""Configure a standalone checkout. Importers supply their own toolchain."""

load("@cxx_rules//config:defs.bzl", "declare_constraints", "project_settings")
load("@cxx_rules//toolchains:clang.bzl", "clang_toolchain")
load("@cxx_rules//toolchains:common.bzl", "project_options")
load("@cxx_rules//toolchains:gcc.bzl", "gcc_toolchain")
load("@prelude//cxx/modules:toolchain.bzl", "module_toolchain")

def cpp_toolchains():
    compiler = read_root_config("cxx", "compiler", "clang")
    settings = project_settings(compiler, package = "toolchains//:")
    declare_constraints(settings)
    clang = compiler == "clang"
    prefix = read_root_config("cxx", "llvm_prefix" if clang else "gcc_prefix", "/usr")
    register = clang_toolchain if clang else gcc_toolchain
    register(settings, prefix = prefix, **project_options(settings, standard = "20"))
    module_toolchain(name = "modules", prefix = prefix, visibility = ["PUBLIC"])
