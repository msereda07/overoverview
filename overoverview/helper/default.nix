# Uses the system's nixpkgs on purpose: the binary has to load the GPU driver the system was built with.
{ pkgs ? import <nixpkgs> { } }:
pkgs.stdenv.mkDerivation {
  name = "overoverview";
  src = pkgs.lib.cleanSourceWith {
    src = ./.;
    filter = path: _: baseNameOf path != "build";
  };
  nativeBuildInputs = with pkgs; [ pkg-config wayland-scanner ];
  buildInputs = with pkgs; [ wayland wayland-protocols libglvnd pango librsvg gdk-pixbuf cjson libxkbcommon ];
  doCheck = true;
  checkTarget = "test";
  installPhase = "install -Dm755 build/overoverview $out/bin/overoverview";
}
