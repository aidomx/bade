use project

# Ruka — Rupa module manager
sources = manager, src
headers = manager

flags = Wall, Wextra, O2, MMD, MP
std = gnu11
compiler = gcc, clang

# Embed the Rupa modules maintained in the sibling rupamod project.
e.modules as mod
mod.archive as archive
mod.src = ../rupamod
mod.extract = /tmp/ruka-system
mod.pattern = .rp

archive.dir = modules
archive.name = rupa_modules
archive.with.tar = true
archive.with.ext = gz

o.binaryName = ruka
o.binaryDir = bin
o.buildDir = build
o.compileCommands = auto
