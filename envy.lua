-- scav's toolchain and package manifest, and envy's root marker.

-- @envy schema "1"
-- @envy version "0.9.1"
-- @envy bin "bin"
-- @envy cache-local "out/.envy"
-- @envy deploy "true"
-- @envy platforms "all"

BUNDLES = {
  ["envy"] = {
    identity = "envy.package-specs@r9",
    source = "https://github.com/envy-package-manager/package-specs.git",
    ref = "21ed35ea163297b4cb6041698483b51d8f4d75e0",
  },
}

PACKAGES = {
  { spec = "envy.cmake@r1", bundle = "envy", options = { version = "4.4.3" } },

  { spec = "envy.ninja@r0", bundle = "envy", options = { version = "1.13.2" } },

  { spec = "envy.doctest-cpp@r0", bundle = "envy", options = { version = "2.5.3" } },

  { spec = "envy.python@r3", bundle = "envy",
    options = { version = "3.14.7", release = "20260901",
                provide_python = true, provide_python3 = true } },
}

-- Behind SCAV_LINT because nothing compiles with them, and on darwin they mean
-- compiling clang once.
if os.getenv("SCAV_LINT") then
  envy.extend(PACKAGES, {
    { spec = "scav.clang-tools@r0",
      source = envy.abspath("envy") .. "/scav.clang-tools.lua",
      options = { version = "22.1.8", tools = { "clang-format", "clang-tidy" } } },
  })
end

-- Behind SCAV_BASELINE because only tools/baseline.py reads them, and that runs
-- by hand at a layout gate rather than as part of any build.
if os.getenv("SCAV_BASELINE") then
  envy.extend(PACKAGES, {
    { spec = "scav.plantuml@r0",
      source = envy.abspath("envy") .. "/scav.plantuml.lua",
      options = { version = "1.2026.7" } },

    { spec = "scav.node@r0",
      source = envy.abspath("envy") .. "/scav.node.lua",
      options = { version = "24.20.0" } },

    { spec = "scav.elkjs@r0",
      source = envy.abspath("envy") .. "/scav.elkjs.lua",
      options = { version = "0.12.0" } },
  })
end
