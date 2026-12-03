{
  description = "an advanced incremental SAT solver";
  inputs = {
    nixpkgs.url = "github:nixos/nixpkgs/nixpkgs-unstable";
    meel-cadiback = {
      url = "github:meelgroup/cadiback/main";
      inputs.nixpkgs.follows = "nixpkgs";
    };
    # meel-cadiback already depends on meel-cadical; reuse that exact input
    # rather than declaring our own, so flake.lock pins a single revision.
    meel-cadical.follows = "meel-cadiback/meel-cadical";
  };
  outputs =
    {
      self,
      nixpkgs,
      meel-cadical,
      meel-cadiback,
    }:
    let
      inherit (nixpkgs) lib;
      systems = lib.intersectLists lib.systems.flakeExposed lib.platforms.linux;
      forAllSystems = lib.genAttrs systems;
      nixpkgsFor = forAllSystems (system: nixpkgs.legacyPackages.${system});
      fs = lib.fileset;

      cryptominisat-package =
        {
          stdenv,
          fetchFromGitHub,
          cmake,
          meel-cadiback,
          meel-cadical,
          pkg-config,
          gmp,
          zlib,
        }:
        stdenv.mkDerivation {
          name = "cryptominisat";
          src = fs.toSource {
            root = ./.;
            fileset = fs.unions [
              ./src
              ./CMakeLists.txt
              ./cmake
              ./scripts
              ./cryptominisat5Config.cmake.in
              ./pyproject.toml
            ];
          };

          nativeBuildInputs = [
            cmake
            pkg-config
          ];
          buildInputs = [
            meel-cadiback
            meel-cadical
            gmp
            zlib
          ];
          cmakeFlags = [
            "-Dcadical_DIR=${meel-cadical}"
            "-Dcadiback_DIR=${meel-cadiback}"
          ];
        };
    in
    {
      packages = forAllSystems (
        system:
        let
          cryptominisat = nixpkgsFor.${system}.callPackage cryptominisat-package {
            meel-cadical = meel-cadical.packages.${system}.meel-cadical;
            meel-cadiback = meel-cadiback.packages.${system}.meel-cadiback;
          };
        in
        {
          inherit cryptominisat;
          cryptominisat5 = cryptominisat;
          default = cryptominisat;
        }
      );
    };
}
