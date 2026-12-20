# Launcher provider update: original art
Framework parent: 99b2012b (pin J v0.1.11).
UI parent cba15e92dbf6e9186cf35eff7cf99054e2bed4cb moves to 11918821052db9d29f741cddce8f70ac43fe5731: one commit on cba15e92.
Reason: the bundled launcher images included third-party artwork (a Sonic box cover, a Tomba! disc label, Pokemon cartridge labels, and Nintendo, Sega, Sony and PlayStation logos). Every image is redrawn as plain shapes at the same file name, size and format. No code change. Only tools/ci/recomp_ui_pin.txt moves a provider record. No qualified-hunk, codegen hash, replay profile or route-source record moves.
Measurement: the recomp-ui test tree passes 81 of 81 on 11918821 (clang, cmake-clang-v1 1.0.14); the module query passes.
