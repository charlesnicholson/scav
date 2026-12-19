# Python functional tests, standard library only, as stamped build steps.

find_package(Python3 3.14 COMPONENTS Interpreter REQUIRED)

# Paths for the tests' JSON config, converted to forward slashes.
foreach(pair
  "SOURCE_DIR;${PROJECT_SOURCE_DIR}"
  "BINARY_DIR;${PROJECT_BINARY_DIR}"
  "CMAKE;${CMAKE_COMMAND}"
  "MAKE_PROGRAM;${CMAKE_MAKE_PROGRAM}"
  "CXX_COMPILER;${CMAKE_CXX_COMPILER}"
  "DOCTEST_DIR;${SCAV_DOCTEST_INCLUDE_DIR}"
  "PYTHON;${Python3_EXECUTABLE}"
)
  list(GET pair 0 name)
  list(GET pair 1 value)
  file(TO_CMAKE_PATH "${value}" SCAV_FT_${name})
endforeach()

set(SCAV_FT_CONFIG "${CMAKE_CURRENT_BINARY_DIR}/scav_build_config.json")
configure_file(scav_build_config.json.in "${SCAV_FT_CONFIG}" @ONLY)

# scav_add_functional_test(<name> [DEPENDS <files>] [TARGETS <targets>])
function(scav_add_functional_test name)
  cmake_parse_arguments(arg "" "" "DEPENDS;TARGETS" ${ARGN})
  scav_stamped_test(func.${name}
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_${name}.py" -v
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test_${name}.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/scavtest.py"
            "${SCAV_FT_CONFIG}"
            ${arg_DEPENDS}
    TARGETS ${arg_TARGETS}
    ENV "SCAV_BUILD_CONFIG=${SCAV_FT_CONFIG}"
    COMMENT "functional ${name}"
  )
endfunction()

# Every corpus chart.
set(scav_corpus_charts
  "${PROJECT_SOURCE_DIR}/test_data/charts/autoclave.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/axis.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/bakery.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/bottler.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/brew.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/conveyor.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/crane.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/dairy.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/dock.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/elevator.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/escalator.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/estop.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/ferry.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/foundry.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/fountain.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/kiln.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/led.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/loom.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/mill.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/ota.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/press.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/printer.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/sawmill.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/shunter.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/tcp.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/tollgate.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/toolchanger.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/vac.scav"
  "${PROJECT_SOURCE_DIR}/test_data/charts/weighbridge.scav"
)

# install_consumer depends on every library and test executable.
get_property(scav_all_libraries GLOBAL PROPERTY SCAV_LIBRARIES)
get_property(scav_all_test_exes GLOBAL PROPERTY SCAV_TEST_EXECUTABLES)
set(scav_installed_files "")
foreach(library IN LISTS scav_all_libraries)
  list(APPEND scav_installed_files "$<TARGET_FILE:${library}>")
endforeach()

scav_add_functional_test(install_consumer
  DEPENDS ${scav_installed_files}
          "$<TARGET_FILE:scav>"
          "${CMAKE_CURRENT_SOURCE_DIR}/consumer/CMakeLists.txt"
          "${CMAKE_CURRENT_SOURCE_DIR}/consumer/main.cpp"
  TARGETS ${scav_all_libraries} ${scav_all_test_exes} scav
)
scav_add_functional_test(dump
  DEPENDS ${scav_corpus_charts}
          "${PROJECT_SOURCE_DIR}/test_data/golden/dump/brew.txt"
          "${PROJECT_SOURCE_DIR}/test_data/golden/dump/vac.txt"
          "${PROJECT_SOURCE_DIR}/test_data/golden/dump/mill.txt"
          "${PROJECT_SOURCE_DIR}/test_data/golden/dump/vac.json"
          "${PROJECT_SOURCE_DIR}/test_data/golden/dump/vac_layout.txt"
          "${PROJECT_SOURCE_DIR}/test_data/golden/dump/vac_layout.json"
          "${PROJECT_SOURCE_DIR}/test_data/golden/layout/corpus_pins.txt"
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
# The loader driven from Python over ctypes, faking a network fetch. Needs the
# shared library, not an archive.
scav_add_functional_test(load
  DEPENDS "${PROJECT_SOURCE_DIR}/test_data/charts/vac.scav"
          "${PROJECT_SOURCE_DIR}/test_data/charts/dock.scav"
          "${PROJECT_SOURCE_DIR}/test_data/charts/led.scav"
          "$<TARGET_FILE:scav_shared>"
          "$<TARGET_FILE:scav>"
  TARGETS scav_shared scav
)
# Layout driven from Python over ctypes, geometry read back through the
# column accessor.
scav_add_functional_test(layout
  DEPENDS "${PROJECT_SOURCE_DIR}/test_data/charts/brew.scav"
          "$<TARGET_FILE:scav_shared>"
  TARGETS scav_shared
)
# `render` over the corpus, plus the side-by-side harness, which reports and skips
# each missing incumbent (PlantUML, elkjs).
scav_add_functional_test(render
  DEPENDS ${scav_corpus_charts}
          "${PROJECT_SOURCE_DIR}/test_data/golden/layout/corpus_pins.txt"
          "${PROJECT_SOURCE_DIR}/tools/baseline.py"
          "${PROJECT_SOURCE_DIR}/assets/font/JetBrainsMono-Regular.ttf"
          "${PROJECT_SOURCE_DIR}/src/draw/gen_font_table.py"
          "${PROJECT_SOURCE_DIR}/src/draw/bundled_font_table.h"
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
scav_add_functional_test(fmt
  DEPENDS ${scav_corpus_charts}
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
scav_add_functional_test(check
  DEPENDS ${scav_corpus_charts}
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
# The element suite through the verbs, and its charts against the unit suite's array.
file(GLOB scav_gauntlet_charts CONFIGURE_DEPENDS
  "${PROJECT_SOURCE_DIR}/test_data/charts/gauntlet/*.scav"
)
scav_add_functional_test(gauntlet
  DEPENDS ${scav_gauntlet_charts}
          "${PROJECT_SOURCE_DIR}/src/layout/gauntlet_tests.cpp"
          "${PROJECT_SOURCE_DIR}/tools/baseline.py"
          "${PROJECT_SOURCE_DIR}/tools/audit.py"
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
# Every chart under test_data/charts, matching what apps/cli embeds.
file(GLOB scav_selftest_charts CONFIGURE_DEPENDS
  "${PROJECT_SOURCE_DIR}/test_data/charts/*.scav"
)
scav_add_functional_test(selftest
  DEPENDS ${scav_selftest_charts}
          "${PROJECT_SOURCE_DIR}/test_data/golden/layout/corpus_hashes.txt"
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
# The decoder against Python's zlib at every level and strategy.
scav_add_functional_test(inflate
  DEPENDS "${PROJECT_SOURCE_DIR}/assets/font/JetBrainsMono-Regular.ttf"
          "$<TARGET_FILE:scav_inflate_driver>"
  TARGETS scav_inflate_driver
)
scav_add_functional_test(deps
  DEPENDS "${PROJECT_SOURCE_DIR}/test_data/charts/vac.scav"
          "${PROJECT_SOURCE_DIR}/test_data/charts/dock.scav"
          "${PROJECT_SOURCE_DIR}/test_data/charts/led.scav"
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
# Sources under src/layout and src/draw, globbed so the stamp tracks new files.
file(GLOB_RECURSE scav_layout_checked_sources CONFIGURE_DEPENDS
  "${PROJECT_SOURCE_DIR}/src/layout/*.h"
  "${PROJECT_SOURCE_DIR}/src/layout/*.cpp"
  "${PROJECT_SOURCE_DIR}/src/draw/*.h"
  "${PROJECT_SOURCE_DIR}/src/draw/*.cpp"
)
scav_add_functional_test(include_subset
  DEPENDS ${scav_layout_checked_sources}
)
# The ABI golden and the generated bindings, run against the shared library.
file(GLOB scav_abi_headers CONFIGURE_DEPENDS
  "${PROJECT_SOURCE_DIR}/include/scav/*.h"
  "${PROJECT_SOURCE_DIR}/src/*/include/scav/*_c.h"
)
scav_add_functional_test(abi
  DEPENDS ${scav_abi_headers}
          ${scav_corpus_charts}
          "${PROJECT_SOURCE_DIR}/abi/scav_abi.json"
          "${PROJECT_SOURCE_DIR}/bindings/python/scav/_abi.py"
          "${PROJECT_SOURCE_DIR}/bindings/python/scav/__init__.py"
          "${PROJECT_SOURCE_DIR}/tools/abi_extract.py"
          "${PROJECT_SOURCE_DIR}/tools/gen_bindings.py"
          "$<TARGET_FILE:scav_shared>"
          "$<TARGET_FILE:scav>"
  TARGETS scav_shared scav
)
scav_add_functional_test(presets
  DEPENDS "${PROJECT_SOURCE_DIR}/CMakePresets.json"
          "${PROJECT_SOURCE_DIR}/tools/gen_presets.py"
)
scav_add_functional_test(provisioning
  DEPENDS "${PROJECT_SOURCE_DIR}/envy.lua"
)
scav_add_functional_test(build_tool
  DEPENDS "${PROJECT_SOURCE_DIR}/tools/build.py"
)
scav_add_functional_test(jitter
  DEPENDS "${PROJECT_SOURCE_DIR}/tools/jitter.py"
          "${PROJECT_SOURCE_DIR}/tools/audit.py"
)
scav_add_functional_test(audit
  DEPENDS "${PROJECT_SOURCE_DIR}/tools/audit.py"
)
# tools/annotate.py's page and report on corpus charts.
scav_add_functional_test(annotate
  DEPENDS "${PROJECT_SOURCE_DIR}/tools/annotate.py"
          ${scav_corpus_charts}
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
# tools/ratchet.py's review checks on the corpus, and the tool on tiny inputs.
file(GLOB_RECURSE scav_review_pins CONFIGURE_DEPENDS
  "${PROJECT_SOURCE_DIR}/test_data/review/pairs/*.pins"
)
scav_add_functional_test(ratchet
  DEPENDS "${PROJECT_SOURCE_DIR}/tools/ratchet.py"
          "${PROJECT_SOURCE_DIR}/tools/annotate.py"
          "${PROJECT_SOURCE_DIR}/tools/pairs.py"
          "${PROJECT_SOURCE_DIR}/test_data/review/checks.txt"
          ${scav_review_pins}
          ${scav_corpus_charts}
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
# tools/pairs.py's blind verdicts on their pinned drawings, and the tool on tiny inputs.
scav_add_functional_test(pairs
  DEPENDS "${PROJECT_SOURCE_DIR}/tools/pairs.py"
          "${PROJECT_SOURCE_DIR}/test_data/review/pairs.txt"
          ${scav_review_pins}
          ${scav_corpus_charts}
          "$<TARGET_FILE:scav>"
  TARGETS scav
)
scav_add_functional_test(ci_anchor
  DEPENDS "${PROJECT_SOURCE_DIR}/.github/workflows/ci.yml"
)
