{
  lib,
  pkgs,
  gitCommit ? "unknown",
}:
pkgs.stdenv.mkDerivation (finalAttrs: {
  name = "wayland-displays";

  # Filtered list of source files
  src = lib.sourceByRegex ./. [
    "meson.build"
    "^src.*"
    "^lib.*"
    "^protocols.*"
    "^resources.*"
    "^tests/unit.*"
    "^scripts.*"
  ];

  env.GIT_COMMIT = gitCommit;

  nativeBuildInputs = with pkgs; [
    meson
    ninja
    pkg-config
    wayland-scanner
  ];

  buildInputs = with pkgs; [
    gtk3
    libepoxy
    wayland
    spdlog
    yaml-cpp
  ];

  meta = {
    mainProgram = "wayland-displays";
  };
})
