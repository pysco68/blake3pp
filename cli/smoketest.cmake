# Cross-platform smoke tests for blake3ppsum and blake3ppgen, run in CMake
# script mode so the same driver works on Linux, macOS and Windows (no
# shell involved).
#
#   cmake -DSUM=<blake3ppsum> -DGEN=<blake3ppgen> -DWORK=<scratch-dir>
#         -DCASE=<name> [-DEMULATOR=<prefix>] -P smoketest.cmake

# Script mode starts from no policy at all, so a CMake that still has the
# OLD behaviour of a policy this file depends on takes it: without this,
# `IN_LIST` below is parsed as three arguments rather than an operator on
# CMake 3.x, and every case fails before it runs a tool. The project's own
# minimum, so the two cannot drift.
cmake_minimum_required(VERSION 3.28)

if(NOT DEFINED SUM OR NOT DEFINED WORK OR NOT DEFINED CASE)
  message(FATAL_ERROR "smoketest.cmake needs -DSUM, -DWORK and -DCASE")
endif()

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

# EMULATOR (optional, e.g. "qemu-aarch64;-L;/usr/aarch64-linux-gnu")
# prefixes every tool invocation on cross builds; empty on native ones.

# What a smoke test's tools may take of the machine. ctest runs these cases in
# parallel and each tool defaults to a worker per core, so without a bound a
# 32-core box runs 32 cases x 32 workers, and the cases spend minutes being
# descheduled, which reads as a hang. Four exercises the parallel paths and
# is the PROCESSORS the tests declare (cli/CMakeLists.txt). The cases that
# are about thread counts pass their own.
set(SMOKE_THREADS 4)

# ERR_VAR names a variable to receive stderr, which is where --diag and
# the usage errors report. Output is decoded as UTF-8, which is what the
# tools write; on Windows, under this file's policy version, execute_process
# would otherwise decode it in the console's code page (CMP0176).
function(run_sum out_var result_var)
  cmake_parse_arguments(RS "" "STDIN;ERR_VAR" "ARGS" ${ARGN})
  if(NOT "--threads" IN_LIST RS_ARGS)
    list(APPEND RS_ARGS --threads ${SMOKE_THREADS})
  endif()
  set(input_args "")
  if(RS_STDIN)
    set(input_args INPUT_FILE "${RS_STDIN}")
  endif()
  execute_process(
    COMMAND ${EMULATOR} "${SUM}" ${RS_ARGS}
    WORKING_DIRECTORY "${WORK}"
    ${input_args}
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    RESULT_VARIABLE res
    ENCODING UTF-8)
  set(${out_var} "${out}" PARENT_SCOPE)
  set(${result_var} "${res}" PARENT_SCOPE)
  if(RS_ERR_VAR)
    set(${RS_ERR_VAR} "${err}" PARENT_SCOPE)
  endif()
endfunction()

# A refusal, pinned: TOOL run with ARGS (and STDIN when given) must exit
# with exactly WANT, say something matching EXPECT on stderr, and write
# nothing to stdout. A crash, a timeout or a refusal for another reason
# fails it, where "exited nonzero" would have passed. EXPECT names the
# tool's own wording, not the OS's error strings, which differ between
# platforms.
function(expect_refused tool what want expect)
  cmake_parse_arguments(ER "" "STDIN" "ARGS" ${ARGN})
  set(args ${ER_ARGS})
  if(NOT "--threads" IN_LIST args)
    list(APPEND args --threads ${SMOKE_THREADS})
  endif()
  set(input_args "")
  if(ER_STDIN)
    set(input_args INPUT_FILE "${ER_STDIN}")
  endif()
  execute_process(
    COMMAND ${EMULATOR} "${tool}" ${args}
    WORKING_DIRECTORY "${WORK}"
    ${input_args}
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    RESULT_VARIABLE res
    TIMEOUT 60
    ENCODING UTF-8)
  if(NOT res STREQUAL "${want}" OR NOT err MATCHES "${expect}"
     OR NOT out STREQUAL "")
    message(FATAL_ERROR "${what}: exit '${res}', want ${want} and stderr "
            "matching '${expect}'; stderr: ${err}; stdout: ${out}")
  endif()
endfunction()

# blake3ppgen under the emulator, at SMOKE_THREADS workers unless ARGS names
# its own --threads (or asks for --help). The other arguments are the
# execute_process() options the cases use, passed through; a macro, so the
# variables they name are set in the case's own scope.
macro(run_gen)
  cmake_parse_arguments(RG "OUTPUT_QUIET;ERROR_QUIET"
    "OUTPUT_FILE;OUTPUT_VARIABLE;RESULT_VARIABLE;ERROR_VARIABLE;WORKING_DIRECTORY;ENCODING;TIMEOUT"
    "ARGS" ${ARGN})
  set(_rg_args ${RG_ARGS})
  if(NOT "--threads" IN_LIST _rg_args AND NOT "--help" IN_LIST _rg_args)
    list(APPEND _rg_args --threads ${SMOKE_THREADS})
  endif()
  set(_rg_opts "")
  foreach(_rg_k OUTPUT_FILE OUTPUT_VARIABLE RESULT_VARIABLE ERROR_VARIABLE
      WORKING_DIRECTORY ENCODING TIMEOUT)
    if(DEFINED RG_${_rg_k})
      list(APPEND _rg_opts ${_rg_k} "${RG_${_rg_k}}")
    endif()
  endforeach()
  foreach(_rg_k OUTPUT_QUIET ERROR_QUIET)
    if(RG_${_rg_k})
      list(APPEND _rg_opts ${_rg_k})
    endif()
  endforeach()
  execute_process(COMMAND ${EMULATOR} "${GEN}" ${_rg_args} ${_rg_opts})
endmacro()

if(CASE STREQUAL "version")
  run_sum(out res ARGS --version)
  if(NOT res EQUAL 0 OR NOT out MATCHES "^blake3ppsum \\(blake3pp ")
    message(FATAL_ERROR "--version failed (rc=${res}): ${out}")
  endif()
  # blake3ppgen reports the same build, under its own name.
  run_gen(ARGS --version OUTPUT_VARIABLE gout RESULT_VARIABLE gres)
  string(REGEX REPLACE "^[^\n]*\n" "" sum_rest "${out}")
  string(REGEX REPLACE "^[^\n]*\n" "" gen_rest "${gout}")
  if(NOT gres EQUAL 0 OR NOT gout MATCHES "^blake3ppgen \\(blake3pp "
     OR NOT gen_rest STREQUAL sum_rest)
    message(FATAL_ERROR "blake3ppgen --version (rc=${gres}): ${gout}")
  endif()

elseif(CASE STREQUAL "empty_stdin")
  # Known answer: BLAKE3 of the empty input.
  file(WRITE "${WORK}/empty" "")
  run_sum(out res STDIN "${WORK}/empty")
  if(NOT res EQUAL 0 OR NOT out MATCHES
     "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262")
    message(FATAL_ERROR "empty-stdin digest wrong (rc=${res}): ${out}")
  endif()

elseif(CASE STREQUAL "stdin_parallel")
  # A multi-window stream on stdin runs the window pipeline over the
  # stream driver when a pool exists; it must agree with the sequential
  # read and with the file pipeline over the same bytes.
  run_gen(ARGS --seed stdin --length 20000000
    OUTPUT_FILE "${WORK}/stream" RESULT_VARIABLE r0)
  run_sum(par res1 ARGS --threads 4 - STDIN "${WORK}/stream")
  run_sum(seq res2 ARGS --threads 1 - STDIN "${WORK}/stream")
  run_sum(file res3 ARGS --threads 4 stream)
  string(SUBSTRING "${par}" 0 64 par_hex)
  string(SUBSTRING "${seq}" 0 64 seq_hex)
  string(SUBSTRING "${file}" 0 64 file_hex)
  if(NOT r0 EQUAL 0 OR NOT res1 EQUAL 0 OR NOT res2 EQUAL 0 OR NOT res3 EQUAL 0
     OR NOT par_hex STREQUAL seq_hex OR NOT par_hex STREQUAL file_hex)
    message(FATAL_ERROR "stdin digests diverge: par=${par_hex} seq=${seq_hex} file=${file_hex}")
  endif()

elseif(CASE STREQUAL "stdin_diag")
  # --diag over a stream: the stream driver supplies the counters, so a
  # diagnosis is printed. The reading depends on the machine and is not
  # asserted.
  run_gen(ARGS --seed diag --length 20000000
    OUTPUT_FILE "${WORK}/stream" RESULT_VARIABLE r0)
  run_sum(out res ERR_VAR err
    ARGS --diag --window 1 --threads 4 - STDIN "${WORK}/stream")
  if(NOT r0 EQUAL 0 OR NOT res EQUAL 0)
    message(FATAL_ERROR "--diag over a stream failed (rc=${res}): ${err}")
  endif()
  if(NOT err MATCHES "diagnosis:" OR NOT err MATCHES "pool busy")
    message(FATAL_ERROR "--diag over a stream reported nothing: ${err}")
  endif()
  if(err MATCHES "sequential path")
    message(FATAL_ERROR "--diag over a stream found no driver: ${err}")
  endif()
  # Standard input with no FILE given is the same one run.
  run_sum(out res3 ERR_VAR err3 ARGS --diag --window 1 STDIN "${WORK}/stream")
  if(NOT res3 EQUAL 0 OR NOT err3 MATCHES "diagnosis:")
    message(FATAL_ERROR "--diag over implicit standard input failed (rc=${res3}): ${err3}")
  endif()
  # One run only, still: a checksum list is several.
  run_sum(out res2 ERR_VAR err2 ARGS --diag --check -)
  if(res2 EQUAL 0)
    message(FATAL_ERROR "--diag --check was accepted")
  endif()

elseif(CASE STREQUAL "sum_diag_file")
  # --diag over one FILE on the pipelined path, and --trace-agents on a
  # file run, which records the pool's agents as well as the windows. The
  # reading depends on the machine and is not asserted; the digests are.
  run_gen(ARGS --seed f --length 20000000
    OUTPUT_FILE "${WORK}/f" RESULT_VARIABLE r0)
  run_sum(ref res0 ARGS f)
  run_sum(out res ERR_VAR err ARGS --diag --window 1 --threads 4 f)
  if(NOT r0 EQUAL 0 OR NOT res0 EQUAL 0 OR NOT res EQUAL 0)
    message(FATAL_ERROR "--diag over a file failed (rc=${res}): ${err}")
  endif()
  if(NOT err MATCHES "diagnosis:" OR NOT err MATCHES "pool busy"
     OR err MATCHES "sequential path")
    message(FATAL_ERROR "--diag over a file reported no reading: ${err}")
  endif()
  run_sum(out2 res2 ERR_VAR err2
    ARGS --trace t.json --trace-agents --window 1 --threads 4 f)
  if(NOT res2 EQUAL 0)
    message(FATAL_ERROR "--trace-agents over a file failed (rc=${res2}): ${err2}")
  endif()
  if(NOT err2 MATCHES "trace: ([0-9]+) window records and ([0-9]+) agent records"
     OR CMAKE_MATCH_1 LESS 1 OR CMAKE_MATCH_2 LESS 1)
    message(FATAL_ERROR "--trace-agents recorded no agents: ${err2}")
  endif()
  if(NOT out STREQUAL ref OR NOT out2 STREQUAL ref)
    message(FATAL_ERROR "a --diag or --trace run changed the digest")
  endif()

elseif(CASE STREQUAL "gen_diag_trace")
  # blake3ppgen's own diagnostics on the pipelined path: --verbose names the
  # write backend, --diag prints a write-side reading, and --trace with
  # --trace-agents writes the windows and the agents that filled them. The
  # reading depends on the machine and is not asserted; the bytes are.
  run_gen(ARGS --seed d --length 20000000 --window 1 --output out
    --verbose --diag --trace gen.json --trace-agents
    WORKING_DIRECTORY "${WORK}" ERROR_VARIABLE err RESULT_VARIABLE res
    ENCODING UTF-8)
  if(NOT res EQUAL 0)
    message(FATAL_ERROR "blake3ppgen --diag --trace failed (rc=${res}): ${err}")
  endif()
  if(NOT err MATCHES "write backend: [^\n]+ \\(pipeline\\)")
    message(FATAL_ERROR "--verbose named no pipelined write backend: ${err}")
  endif()
  if(NOT err MATCHES "diagnosis: [^\n]+ \\(write side\\)")
    message(FATAL_ERROR "--diag reported no write-side reading: ${err}")
  endif()
  if(NOT err MATCHES "trace: ([0-9]+) window records and ([0-9]+) agent records"
     OR CMAKE_MATCH_1 LESS 1 OR CMAKE_MATCH_2 LESS 1)
    message(FATAL_ERROR "--trace-agents recorded no agents: ${err}")
  endif()
  if(NOT EXISTS "${WORK}/gen.json")
    message(FATAL_ERROR "--trace wrote no file")
  endif()
  run_gen(ARGS --seed d --length 20000000
    OUTPUT_FILE "${WORK}/ref" RESULT_VARIABLE r2)
  file(SHA256 "${WORK}/out" got)
  file(SHA256 "${WORK}/ref" want)
  if(NOT r2 EQUAL 0 OR NOT got STREQUAL want)
    message(FATAL_ERROR "a --diag --trace run wrote different bytes")
  endif()

elseif(CASE STREQUAL "trace_inputs")
  # Trace storage is sized before the run, so an input whose size is not
  # a FILE argument must still get room for its windows: standard input
  # with no FILE given, and the files a --check list names.
  run_gen(ARGS --seed trace --length 20000000
    OUTPUT_FILE "${WORK}/stream" RESULT_VARIABLE r0)
  run_sum(sums res0 ARGS stream)
  file(WRITE "${WORK}/sums" "${sums}")
  run_sum(out res1 ERR_VAR err1 ARGS --trace t1.json --window 1
    STDIN "${WORK}/stream")
  run_sum(out res2 ERR_VAR err2 ARGS --trace t2.json --window 1 --check sums)
  file(COPY_FILE "${WORK}/stream" "${WORK}/stream2")
  run_sum(out res3 ERR_VAR err3 ARGS --trace t3.json --window 1 stream stream2)
  if(NOT r0 EQUAL 0 OR NOT res0 EQUAL 0 OR NOT res1 EQUAL 0 OR NOT res2 EQUAL 0
     OR NOT res3 EQUAL 0)
    message(FATAL_ERROR "a traced run failed (rc=${res1}, ${res2}, ${res3}): "
      "${err1} ${err2} ${err3}")
  endif()
  foreach(err IN ITEMS "${err1}" "${err2}" "${err3}")
    if(NOT err MATCHES "trace: ([0-9]+) window records" OR CMAKE_MATCH_1 LESS 19
       OR err MATCHES "dropped")
      message(FATAL_ERROR "the trace had no room for the run's windows: ${err}")
    endif()
  endforeach()
  # The driver event carries the device's depth, the lanes' queueing and
  # the backend that read.
  file(READ "${WORK}/t1.json" json)
  if(NOT json MATCHES "\"device_depth\":[0-9]+" OR NOT json MATCHES "\"lane_wait_ns\":[0-9]+"
     OR NOT json MATCHES "\"read_backend\":\"[^\"]+\"")
    message(FATAL_ERROR "the driver event lacks the device and backend fields")
  endif()
  # Several files hash over one shared context, whose trace still names
  # the backend that read them.
  file(READ "${WORK}/t3.json" json)
  if(NOT json MATCHES "\"read_backend\":\"[^\"]+\"")
    message(FATAL_ERROR "a several-file trace names no read backend")
  endif()

elseif(CASE STREQUAL "batch_no_async")
  # --no-async reaches every path: several files and a --check list, which
  # hash over one shared context, read through the backend one file gets.
  # The trace names the backend that read; without an async engine in the
  # build all three are synchronous and agree anyway.
  run_gen(ARGS --seed batch --length 1048576
    OUTPUT_FILE "${WORK}/a" RESULT_VARIABLE r0)
  file(COPY_FILE "${WORK}/a" "${WORK}/b")
  run_sum(sums res0 ERR_VAR err0 ARGS --no-async --trace one.json a)
  run_sum(sums res1 ERR_VAR err1 ARGS --no-async --trace many.json a b)
  file(WRITE "${WORK}/sums" "${sums}")
  run_sum(out res2 ERR_VAR err2 ARGS --no-async --trace check.json --check sums)
  if(NOT r0 EQUAL 0 OR NOT res0 EQUAL 0 OR NOT res1 EQUAL 0 OR NOT res2 EQUAL 0)
    message(FATAL_ERROR "a --no-async run failed (rc=${res0}, ${res1}, ${res2}): "
      "${err0} ${err1} ${err2}")
  endif()
  set(backends "")
  foreach(t IN ITEMS one many check)
    file(READ "${WORK}/${t}.json" json)
    if(NOT json MATCHES "\"read_backend\":\"([^\"]+)\"")
      message(FATAL_ERROR "the ${t} trace names no read backend")
    endif()
    list(APPEND backends "${t}: ${CMAKE_MATCH_1}")
    set(backend_${t} "${CMAKE_MATCH_1}")
  endforeach()
  if(NOT backend_many STREQUAL backend_one OR NOT backend_check STREQUAL backend_one)
    list(JOIN backends ", " backends)
    message(FATAL_ERROR "--no-async read through different backends: ${backends}")
  endif()

elseif(CASE STREQUAL "check_roundtrip")
  file(WRITE "${WORK}/f" "hello blake3pp")
  run_sum(sums res ARGS f)
  if(NOT res EQUAL 0)
    message(FATAL_ERROR "hashing failed (rc=${res})")
  endif()
  file(WRITE "${WORK}/sums" "${sums}")
  run_sum(out res ARGS --check sums)
  if(NOT res EQUAL 0)
    message(FATAL_ERROR "--check rejected its own output (rc=${res}): ${out}")
  endif()

  # Corrupt the first hex digit; --check must now fail with exit code 1.
  string(SUBSTRING "${sums}" 0 1 first)
  if(first STREQUAL "0")
    set(flipped "1")
  else()
    set(flipped "0")
  endif()
  string(SUBSTRING "${sums}" 1 -1 rest)
  file(WRITE "${WORK}/bad_sums" "${flipped}${rest}")
  run_sum(out res ARGS --check bad_sums)
  if(res EQUAL 0)
    message(FATAL_ERROR "--check accepted a corrupted checksum")
  endif()

elseif(CASE STREQUAL "check_batched")
  # Several files verify over one context (the batched path), and the
  # lines come back in list order with one bad digest among them. Each
  # file is written at a different size so the windows differ.
  file(WRITE "${WORK}/one" "first file")
  string(REPEAT "second file " 4000 bulk)
  file(WRITE "${WORK}/two" "${bulk}")
  file(WRITE "${WORK}/three" "third file")
  run_sum(sums res ARGS one two three)
  if(NOT res EQUAL 0)
    message(FATAL_ERROR "hashing failed (rc=${res})")
  endif()
  file(WRITE "${WORK}/sums" "${sums}")
  run_sum(out res ARGS --check sums)
  if(NOT res EQUAL 0 OR NOT out MATCHES "one: OK.*two: OK.*three: OK")
    message(FATAL_ERROR "batched --check lost files or their order (rc=${res}): ${out}")
  endif()

  # The middle line's digest is corrupted: that file alone must FAIL, and
  # the two around it must still be reported, in order.
  string(REPLACE "\n" ";" lines "${sums}")
  set(bad "")
  foreach(line ${lines})
    if(line MATCHES "two$")
      string(SUBSTRING "${line}" 1 -1 rest)
      string(SUBSTRING "${line}" 0 1 first)
      if(first STREQUAL "0")
        set(line "1${rest}")
      else()
        set(line "0${rest}")
      endif()
    endif()
    string(APPEND bad "${line}\n")
  endforeach()
  file(WRITE "${WORK}/bad_sums" "${bad}")
  run_sum(out res ARGS --check bad_sums)
  if(res EQUAL 0 OR NOT out MATCHES "one: OK.*two: FAILED.*three: OK")
    message(FATAL_ERROR "batched --check mislabelled the corrupted file (rc=${res}): ${out}")
  endif()

elseif(CASE STREQUAL "check_empty_list")
  # A list without one well-formed line verifies nothing and fails, as an
  # empty or comment-only list does in sha256sum -c; so does a list that
  # cannot be read (a directory), which is reported as the read error it
  # is and not as a list without lines. Windows refuses the open instead.
  file(WRITE "${WORK}/empty_list" "")
  file(WRITE "${WORK}/comment_list" "# only a comment\n\n# and another\n")
  foreach(list IN ITEMS empty_list comment_list)
    run_sum(out res ERR_VAR err ARGS --check ${list})
    if(NOT res EQUAL 1 OR NOT err MATCHES "${list}: no properly formatted checksum lines found")
      message(FATAL_ERROR "--check of ${list} did not fail (rc=${res}): ${err}")
    endif()
  endforeach()
  run_sum(out res ERR_VAR err ARGS --check - STDIN "${WORK}/comment_list")
  if(NOT res EQUAL 1 OR NOT err MATCHES "no properly formatted checksum lines found")
    message(FATAL_ERROR "--check of a comment-only stdin did not fail (rc=${res}): ${err}")
  endif()
  file(MAKE_DIRECTORY "${WORK}/dir")
  if(CMAKE_HOST_WIN32)
    set(dir_error "dir: cannot open")
  else()
    set(dir_error "dir: read error")
  endif()
  run_sum(out res ERR_VAR err ARGS --check dir)
  if(NOT res EQUAL 1 OR NOT err MATCHES "${dir_error}"
     OR err MATCHES "no properly formatted checksum lines found")
    message(FATAL_ERROR "--check of a directory (rc=${res}): ${err}")
  endif()

elseif(CASE STREQUAL "check_crlf")
  # A list with CRLF line endings verifies as a file and on stdin, over
  # the batched path (two files) and the sequential one.
  file(WRITE "${WORK}/one" "first file")
  file(WRITE "${WORK}/two" "second file")
  run_sum(sums res ARGS one two)
  if(NOT res EQUAL 0)
    message(FATAL_ERROR "hashing failed (rc=${res})")
  endif()
  # file(WRITE) on Windows writes every "\n" as CRLF already, so the
  # endings are set by NEWLINE_STYLE, which writes the same bytes on every
  # platform.
  file(CONFIGURE OUTPUT "${WORK}/crlf_sums" CONTENT "${sums}" @ONLY
       NEWLINE_STYLE CRLF)
  run_sum(out1 res1 ERR_VAR err1 ARGS --check crlf_sums)
  run_sum(out2 res2 ERR_VAR err2 ARGS --check - STDIN "${WORK}/crlf_sums")
  run_sum(out3 res3 ERR_VAR err3 ARGS --threads 1 --check crlf_sums)
  foreach(i 1 2 3)
    if(NOT res${i} EQUAL 0 OR NOT out${i} MATCHES "one: OK\ntwo: OK\n")
      message(FATAL_ERROR "CRLF list run ${i} failed (rc=${res${i}}): ${out${i}} ${err${i}}")
    endif()
  endforeach()

elseif(CASE STREQUAL "check_names")
  # Names the format has to carry exactly: a leading space everywhere; a
  # leading '*', a newline, a backslash and a carriage return where the
  # filesystem allows them. blake3ppsum writes them (escaped where the
  # name holds '\', newline or CR) and --check reads them back, on the
  # batched and the sequential path.
  set(names " lead")
  if(NOT CMAKE_HOST_WIN32)
    list(APPEND names "*star" "nl\nname" "back\\slash" "cr\rname")
  endif()
  foreach(name IN LISTS names)
    file(WRITE "${WORK}/${name}" "content of ${name}")
  endforeach()
  run_sum(sums res ARGS ${names})
  run_sum(seq res2 ARGS --threads 1 ${names})
  if(NOT res EQUAL 0 OR NOT res2 EQUAL 0 OR NOT sums STREQUAL seq)
    message(FATAL_ERROR "hashing the names failed (rc=${res}, ${res2}):\n${sums}\n${seq}")
  endif()
  # A newline in front, so that every line, the first included, follows one.
  set(lines "\n${sums}")
  if(NOT lines MATCHES "\n[0-9a-f]+   lead\n")
    message(FATAL_ERROR "the leading space was not written: ${sums}")
  endif()
  if(NOT CMAKE_HOST_WIN32)
    if(NOT lines MATCHES "\n[0-9a-f]+  \\*star\n"
       OR NOT lines MATCHES "\n\\\\[0-9a-f]+  nl\\\\nname\n"
       OR NOT lines MATCHES "\n\\\\[0-9a-f]+  back\\\\\\\\slash\n"
       OR NOT lines MATCHES "\n\\\\[0-9a-f]+  cr\\\\rname\n")
      message(FATAL_ERROR "the names were not written escaped: ${sums}")
    endif()
  endif()
  file(WRITE "${WORK}/sums" "${sums}")
  foreach(threads 4 1)
    run_sum(out res ERR_VAR err ARGS --threads ${threads} --check sums)
    if(NOT res EQUAL 0)
      message(FATAL_ERROR "--check --threads ${threads} rejected the names (rc=${res}): ${out} ${err}")
    endif()
    set(expect " lead: OK\n")
    if(NOT CMAKE_HOST_WIN32)
      list(APPEND expect "*star: OK\n" "\\nl\\nname: OK\n" "\\back\\\\slash: OK\n"
                         "\\cr\\rname: OK\n")
    endif()
    foreach(line IN LISTS expect)
      string(FIND "${out}" "${line}" at)
      if(at LESS 0)
        message(FATAL_ERROR "--check --threads ${threads} lacks '${line}': ${out}")
      endif()
    endforeach()
  endforeach()

elseif(CASE STREQUAL "check_escaped_line")
  # Hand-written lines in the GNU escaped form: the leading backslash is
  # not part of the digest, and "\\" in the name is one backslash. On
  # Windows that backslash is a path separator, so the name is a file in
  # a directory there. The digest is that of the empty input.
  set(empty_hex "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262")
  if(CMAKE_HOST_WIN32)
    file(WRITE "${WORK}/back/slash" "")
  else()
    file(WRITE "${WORK}/back\\slash" "")
  endif()
  file(WRITE "${WORK}/plain" "")
  file(WRITE "${WORK}/sums"
    "\\${empty_hex}  back\\\\slash\n\\${empty_hex} *back\\\\slash\n\\${empty_hex}  plain\n")
  run_sum(out res ERR_VAR err ARGS --threads 1 --check sums)
  string(FIND "${out}" "\\back\\\\slash: OK\n\\back\\\\slash: OK\nplain: OK\n" at)
  if(NOT res EQUAL 0 OR at LESS 0)
    message(FATAL_ERROR "escaped lines did not verify (rc=${res}): ${out} ${err}")
  endif()

elseif(CASE STREQUAL "check_nonhex")
  # A digest field of even length that is not hex is a malformed line, not
  # a mismatch.
  file(WRITE "${WORK}/f" "hello blake3pp")
  run_sum(sums res ARGS f)
  string(REPEAT "g0" 32 nonhex)
  file(WRITE "${WORK}/list" "${sums}${nonhex}  f\n")
  run_sum(out res ERR_VAR err ARGS --check list)
  if(NOT res EQUAL 1 OR NOT out STREQUAL "f: OK\n"
     OR NOT err MATCHES "list:2: malformed line"
     OR NOT err MATCHES "WARNING: 1 line is improperly formatted"
     OR err MATCHES "did NOT match")
    message(FATAL_ERROR "a non-hex digest was not reported malformed (rc=${res}): ${out} ${err}")
  endif()

elseif(CASE STREQUAL "check_counts")
  # The closing summary counts malformed lines, files that could not be
  # read and mismatches apart: here 2, 1 and 3, on the batched and the
  # sequential path. A list that cannot be opened is reported on its own
  # and is not a listed file.
  set(empty_hex "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262")
  string(REPEAT "0" 64 zeros)
  file(WRITE "${WORK}/f" "hello blake3pp")
  run_sum(sums res ARGS f)
  file(WRITE "${WORK}/list"
    "${sums}abc f\n\\${empty_hex}  bad\\qescape\n${zeros}  nofile\n"
    "${zeros}  f\n${zeros} *f\n${empty_hex}  f\n")
  foreach(threads 4 1)
    run_sum(out res ERR_VAR err ARGS --threads ${threads} --check list)
    if(NOT res EQUAL 1 OR NOT out MATCHES "^f: OK\n"
       OR NOT err MATCHES "WARNING: 2 lines are improperly formatted"
       OR NOT err MATCHES "WARNING: 1 listed file could not be read"
       OR NOT err MATCHES "WARNING: 3 computed checksums did NOT match")
      message(FATAL_ERROR "--check --threads ${threads} miscounted (rc=${res}): ${out} ${err}")
    endif()
  endforeach()
  run_sum(out res ERR_VAR err ARGS --check list nolist)
  if(NOT res EQUAL 1 OR NOT err MATCHES "nolist: cannot open"
     OR NOT err MATCHES "WARNING: 1 listed file could not be read")
    message(FATAL_ERROR "a missing list was not counted (rc=${res}): ${err}")
  endif()

elseif(CASE STREQUAL "check_quiet")
  # --quiet drops the OK lines, --status every verdict line and warning
  # but not why a file could not be read, and --ignore-missing skips a
  # file that does not exist, failing a list in which nothing verified;
  # on the batched and the sequential path. Each needs --check.
  string(REPEAT "0" 64 zeros)
  file(WRITE "${WORK}/a" "a\n")
  file(WRITE "${WORK}/b" "b\n")
  run_sum(sums res ARGS a b)
  file(WRITE "${WORK}/good" "${sums}")
  file(WRITE "${WORK}/mixed" "${sums}${zeros}  b\n${zeros}  nofile\nnot a line\n")
  file(WRITE "${WORK}/partial" "${sums}${zeros}  nofile\n")
  file(WRITE "${WORK}/absent" "${zeros}  nofile\n${zeros}  gone\n")
  file(WRITE "${WORK}/stray" "not a line\n${zeros}  nofile\n")
  foreach(threads 4 1)
    set(t --threads ${threads})
    run_sum(out res ERR_VAR err ARGS ${t} --check --quiet good)
    if(NOT res EQUAL 0 OR NOT out STREQUAL "")
      message(FATAL_ERROR "--quiet, all OK (${t}): rc=${res}, stdout: ${out}")
    endif()
    run_sum(out res ERR_VAR err ARGS ${t} --check --status good)
    if(NOT res EQUAL 0 OR NOT out STREQUAL "" OR NOT err STREQUAL "")
      message(FATAL_ERROR "--status, all OK (${t}): rc=${res}: ${out} ${err}")
    endif()
    run_sum(out res ERR_VAR err ARGS ${t} --check --quiet mixed)
    if(NOT res EQUAL 1 OR out MATCHES ": OK"
       OR NOT out MATCHES "(^|\n)b: FAILED\r?\n"
       OR NOT out MATCHES "(^|\n)nofile: FAILED open or read\r?\n"
       OR NOT err MATCHES "WARNING: 1 computed checksum did NOT match")
      message(FATAL_ERROR "--quiet, mixed (${t}): rc=${res}: ${out} ${err}")
    endif()
    run_sum(out res ERR_VAR err ARGS ${t} --check --status mixed)
    if(NOT res EQUAL 1 OR NOT out STREQUAL "" OR NOT err MATCHES "nofile: "
       OR err MATCHES "malformed|WARNING")
      message(FATAL_ERROR "--status, mixed (${t}): rc=${res}: ${out} ${err}")
    endif()
    run_sum(out res ERR_VAR err ARGS ${t} --check --ignore-missing partial)
    if(NOT res EQUAL 0 OR NOT out MATCHES "^a: OK\r?\nb: OK\r?\n$"
       OR NOT err STREQUAL "")
      message(FATAL_ERROR "--ignore-missing (${t}): rc=${res}: ${out} ${err}")
    endif()
    run_sum(out res ERR_VAR err ARGS ${t} --check --ignore-missing absent)
    if(NOT res EQUAL 1 OR NOT out STREQUAL ""
       OR NOT err MATCHES "absent: no file was verified")
      message(FATAL_ERROR "--ignore-missing, nothing verified (${t}): "
              "rc=${res}: ${out} ${err}")
    endif()
    # A malformed line and a missing file: --status drops the line's
    # warning and keeps the list's error; nothing verified fails it.
    run_sum(out res ERR_VAR err ARGS ${t} --check --status --ignore-missing stray)
    if(NOT res EQUAL 1 OR NOT out STREQUAL "" OR err MATCHES "malformed"
       OR NOT err MATCHES "stray: no file was verified")
      message(FATAL_ERROR "--status --ignore-missing, malformed and missing "
              "(${t}): rc=${res}: ${out} ${err}")
    endif()
  endforeach()
  foreach(flag --quiet --status --ignore-missing)
    expect_refused("${SUM}" "${flag} without --check" 2 "requires --check"
      ARGS ${flag} a)
  endforeach()

elseif(CASE STREQUAL "digest_forms")
  # --no-names prints the digest field of the named line, on the batched
  # and the sequential path; --seek S --length L is bytes S to S+L-1 of
  # the output, here across a 64-byte block boundary; --raw writes the
  # bytes the hex spells. --raw takes one input, --seek stops at the end
  # of BLAKE3's 2^64 - 1 bytes, and none of the three goes with --check.
  file(WRITE "${WORK}/a" "a\n")
  file(WRITE "${WORK}/b" "b\n")
  foreach(threads 4 1)
    run_sum(named r1 ARGS --threads ${threads} a b)
    run_sum(bare r2 ARGS --threads ${threads} --no-names a b)
    string(REGEX REPLACE "  [ab]\r?\n" "\n" stripped "${named}")
    if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT bare STREQUAL stripped)
      message(FATAL_ERROR "--no-names (--threads ${threads}): ${bare}")
    endif()
  endforeach()
  run_sum(full r1 ARGS --no-names --length 200 a)
  run_sum(slice r2 ARGS --no-names --seek 70 --length 100 a)
  string(SUBSTRING "${full}" 140 200 want)
  if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT slice MATCHES "^${want}\r?\n$")
    message(FATAL_ERROR "--seek 70 --length 100 is not bytes 70-169: ${slice}")
  endif()
  execute_process(COMMAND ${EMULATOR} "${SUM}" --threads ${SMOKE_THREADS} --raw --length 100 a
    WORKING_DIRECTORY "${WORK}" OUTPUT_FILE "${WORK}/raw" RESULT_VARIABLE r)
  file(READ "${WORK}/raw" raw HEX)
  string(SUBSTRING "${full}" 0 200 want)
  if(NOT r EQUAL 0 OR NOT raw STREQUAL want)
    message(FATAL_ERROR "--raw is not the hex's bytes (exit ${r}): ${raw}")
  endif()
  expect_refused("${SUM}" "--raw with two inputs" 2 "--raw takes one input"
    ARGS --raw a b)
  run_sum(last r3 ARGS --no-names --seek 18446744073709551614 --length 1 a)
  if(NOT r3 EQUAL 0 OR NOT last MATCHES "^[0-9a-f][0-9a-f]\r?\n$")
    message(FATAL_ERROR "--seek 2^64-2 --length 1, the output's last byte "
            "(exit ${r3}): ${last}")
  endif()
  expect_refused("${SUM}" "--seek past the output's end" 2
    "runs past the end of BLAKE3's output"
    ARGS --seek 18446744073709551615 --length 2 a)
  foreach(flag --raw --no-names "--seek;1")
    expect_refused("${SUM}" "${flag} with --check" 2
      "(--check excludes --|excludes --check)" ARGS ${flag} --check a)
  endforeach()

elseif(CASE STREQUAL "file_lists")
  # --files-from and --files0-from hash the names a list holds as FILE
  # operands are; --zero ends each output line with a NUL and leaves the
  # name unescaped, and --check --zero reads such a list back. Names with
  # a tab, a backslash or a newline are left out on Windows, which does
  # not allow them.
  set(names "a b" "x#y" "ü")
  if(NOT CMAKE_HOST_WIN32)
    list(APPEND names "t\tb" "bs\\x" "nl\nx")
  endif()
  foreach(n IN LISTS names)
    file(WRITE "${WORK}/${n}" "${n}\n")
  endforeach()
  # A newline list cannot hold a name with a newline. Its lines end in
  # CRLF and a blank line follows the first, which the list drops and
  # skips. file(WRITE) on Windows writes every "\n" as CRLF already, so
  # the endings are set by NEWLINE_STYLE, which writes the same bytes on
  # every platform.
  set(plain ${names})
  list(FILTER plain EXCLUDE REGEX "\n")
  run_sum(want r ARGS ${plain})
  list(GET plain 0 first)
  list(SUBLIST plain 1 -1 rest)
  list(JOIN rest "\n" rest)
  file(CONFIGURE OUTPUT "${WORK}/list" CONTENT "${first}\n\n${rest}\n" @ONLY
       NEWLINE_STYLE CRLF)
  run_sum(out r1 ARGS --files-from list)
  run_sum(piped r2 ARGS --files-from - STDIN "${WORK}/list")
  if(NOT r EQUAL 0 OR NOT r1 EQUAL 0 OR NOT r2 EQUAL 0
     OR NOT out STREQUAL want OR NOT piped STREQUAL want)
    message(FATAL_ERROR "--files-from (exit ${r1}, ${r2}): ${out} | ${piped}")
  endif()

  # --zero: each name's digest, two spaces, the name as it is, a NUL.
  execute_process(COMMAND ${EMULATOR} "${SUM}" --threads ${SMOKE_THREADS}
      --zero ${names}
    WORKING_DIRECTORY "${WORK}" OUTPUT_FILE "${WORK}/zlist" RESULT_VARIABLE r)
  run_sum(lines r2 ARGS --no-names ${names})
  string(REGEX MATCHALL "[0-9a-f]+" digests "${lines}")
  list(LENGTH names count)
  math(EXPR last "${count} - 1")
  set(want_hex "")
  foreach(i RANGE ${last})
    list(GET digests ${i} d)
    list(GET names ${i} n)
    file(WRITE "${WORK}/record" "${d}  ${n}")
    file(READ "${WORK}/record" h HEX)
    string(APPEND want_hex "${h}00")
  endforeach()
  file(READ "${WORK}/zlist" got HEX)
  if(NOT r EQUAL 0 OR NOT got STREQUAL want_hex)
    message(FATAL_ERROR "--zero output (exit ${r}): ${got}, want ${want_hex}")
  endif()
  execute_process(COMMAND ${EMULATOR} "${SUM}" --threads ${SMOKE_THREADS}
      --check --zero zlist
    WORKING_DIRECTORY "${WORK}" OUTPUT_FILE "${WORK}/verdicts"
    RESULT_VARIABLE r)
  file(READ "${WORK}/verdicts" v HEX)
  string(REGEX MATCHALL "3a204f4b00" oks "${v}")
  list(LENGTH oks n_ok)
  if(NOT r EQUAL 0 OR NOT n_ok EQUAL count)
    message(FATAL_ERROR "--check --zero: exit ${r}, ${n_ok} of ${count} OK")
  endif()

  # --files0-from takes every name, and an empty record is an error for
  # that entry.
  if(PYTHON)
    execute_process(COMMAND "${PYTHON}" -c
      "import sys; n = sys.argv[2:]; open(sys.argv[1], 'wb').write(b''.join(x.encode() + b'\\0' for x in n[:1] + [''] + n[1:]))"
      "${WORK}/list0" ${names} RESULT_VARIABLE pr)
    run_sum(want_all r1 ARGS ${names})
    run_sum(out r ERR_VAR err ARGS --files0-from list0)
    if(NOT pr EQUAL 0 OR NOT r EQUAL 1 OR NOT out STREQUAL want_all
       OR NOT err MATCHES "list0:2: empty file name")
      message(FATAL_ERROR "--files0-from (exit ${r}): ${out} ${err}")
    endif()
  else()
    message(STATUS "--files0-from skipped: no Python to write the list")
  endif()

  # "-" in a list read from standard input is an error for that entry.
  file(WRITE "${WORK}/dash" "-\nx#y\n")
  run_sum(out r ERR_VAR err ARGS --files-from - STDIN "${WORK}/dash")
  if(NOT r EQUAL 1 OR NOT out MATCHES "^[0-9a-f]+  x#y\r?\n$"
     OR NOT err MATCHES "-:1: '-' cannot be read: standard input holds the list")
    message(FATAL_ERROR "'-' in a list on stdin (exit ${r}): ${out} ${err}")
  endif()
  # The key on standard input goes with a list from a file; a "-" entry
  # of that list is then an error for that entry alone.
  file(WRITE "${WORK}/hexkey"
    "3031323334353637383961626364656630313233343536373839616263646566")
  run_sum(keyed r1 ARGS --keyed hexkey ${plain})
  run_sum(out r2 ARGS --keyed - --files-from list STDIN "${WORK}/hexkey")
  if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT out STREQUAL keyed)
    message(FATAL_ERROR "--keyed - with --files-from (exit ${r2}): ${out}")
  endif()
  run_sum(out r ERR_VAR err ARGS --keyed - --files-from dash STDIN "${WORK}/hexkey")
  if(NOT r EQUAL 1 OR NOT out MATCHES "^[0-9a-f]+  x#y\r?\n$"
     OR NOT err MATCHES "dash:1: '-' cannot be read: standard input holds the key")
    message(FATAL_ERROR "'-' in a keyed list (exit ${r}): ${out} ${err}")
  endif()
  expect_refused("${SUM}" "--files-from with a FILE operand" 2
    "take no FILE operands" ARGS --files-from list "x#y")
  expect_refused("${SUM}" "a --files-from list that is not there" 2
    "nolist: cannot open" ARGS --files-from nolist)
  # A directory opens but does not read: the list fails the run, and is
  # not taken as ended. Windows refuses the open instead.
  if(NOT CMAKE_HOST_WIN32)
    file(MAKE_DIRECTORY "${WORK}/listdir")
    run_sum(out r ERR_VAR err ARGS --files-from listdir)
    if(NOT r EQUAL 1 OR NOT out STREQUAL "" OR NOT err MATCHES "listdir: read error")
      message(FATAL_ERROR "--files-from of a directory (exit ${r}): ${out} ${err}")
    endif()
  endif()
  expect_refused("${SUM}" "--files-from with --check" 2 "excludes"
    ARGS --files-from list --check)

elseif(CASE STREQUAL "verbose_settings")
  # -v reports on stderr the kernel and the threads, then for one input
  # its path, read rung and plan, for a stream its geometry, and for
  # several the context their batches shared; stdout is what it is
  # without -v. The rung's name is the platform's and may carry a reason
  # in brackets, so the line is matched from the geometry that follows.
  set(chunk "0123456789abcdef")
  string(REPEAT "${chunk}" 65536 mib)
  file(WRITE "${WORK}/big" "${mib}${mib}")
  file(WRITE "${WORK}/a" "a\n")
  run_sum(quiet r0 ARGS big)
  foreach(threads 4 1)
    if(threads EQUAL 4)
      set(path "pipelined, .+, [^,\n]+ windows, planned read depth [0-9]+, [0-9]+ windows? planned")
      set(many "batched over one context: [0-9]+ windows of [^,\n]+ \\([^)]+\\), planned read depth [0-9]+ per file; the read rung is each file's own and is not reported")
      set(stream "-: stream, [^,\n]+ windows, [0-9]+ of them")
    else()
      set(path "sequential, .+, [^,\n]+ windows, planned read depth [0-9]+\r?\n")
      set(many "files hashed one at a time")
      set(stream "-: read on this thread")
    endif()
    run_sum(out r ERR_VAR err ARGS --threads ${threads} -v big)
    if(NOT r EQUAL 0 OR NOT out STREQUAL quiet
       OR NOT err MATCHES "kernel [a-z0-9_]+ \\(--arch auto\\), ${threads} threads?"
       OR NOT err MATCHES "big: ${path}")
      message(FATAL_ERROR "-v, one file (--threads ${threads}): ${err}")
    endif()
    run_sum(out r ERR_VAR err ARGS --threads ${threads} -v STDIN "${WORK}/big")
    if(NOT r EQUAL 0 OR NOT err MATCHES "${stream}")
      message(FATAL_ERROR "-v, stdin (--threads ${threads}): ${err}")
    endif()
    run_sum(out r ERR_VAR err ARGS --threads ${threads} -v big a)
    if(NOT r EQUAL 0 OR NOT err MATCHES "${many}")
      message(FATAL_ERROR "-v, two files (--threads ${threads}): ${err}")
    endif()
  endforeach()
  run_gen(ARGS --seed s --length 16 -v OUTPUT_QUIET ERROR_VARIABLE err
    RESULT_VARIABLE r)
  if(NOT r EQUAL 0 OR NOT err MATCHES "blake3ppgen: kernel [a-z0-9_]+, ${SMOKE_THREADS} threads")
    message(FATAL_ERROR "blake3ppgen -v: ${err}")
  endif()

elseif(CASE STREQUAL "arena")
  # --arena sets the window memory the files read at once share, for one
  # file too, which then reads through the context; the digests are the
  # ones without it. A request below one file's reads is raised, and said
  # so. Standard input, --no-async, --diag and --raw do not read through
  # the context, so --arena with them is refused.
  set(chunk "0123456789abcdef")
  string(REPEAT "${chunk}" 65536 mib)
  file(WRITE "${WORK}/big" "${mib}${mib}${mib}")
  file(WRITE "${WORK}/a" "a\n")
  run_sum(want r0 ARGS big a)
  run_sum(out r ERR_VAR err ARGS -v --arena 16 --window 1 big a)
  if(NOT r EQUAL 0 OR NOT out STREQUAL want
     OR NOT err MATCHES "batched over one context: 16 windows of 1 MiB \\(16 MiB\\)")
    message(FATAL_ERROR "--arena 16 --window 1, two files (exit ${r}): ${err}")
  endif()
  run_sum(want r0 ARGS big)
  run_sum(out r ERR_VAR err ARGS -v --arena 16 --window 1 big)
  if(NOT r EQUAL 0 OR NOT out STREQUAL want
     OR NOT err MATCHES "big: through one context, .*16 windows of 1 MiB \\(16 MiB\\)")
    message(FATAL_ERROR "--arena 16 --window 1, one file (exit ${r}): ${err}")
  endif()
  run_sum(out r ERR_VAR err ARGS --arena 1 --window 1 --qd 4 big)
  if(NOT r EQUAL 0 OR NOT out STREQUAL want
     OR NOT err MATCHES "--arena 1 MiB is 1 window of 1 MiB; the arena is 4 MiB \\(4 windows\\)")
    message(FATAL_ERROR "--arena below the reads (exit ${r}): ${err}")
  endif()
  expect_refused("${SUM}" "--arena on standard input" 2
    "--arena applies to files" ARGS --arena 16 STDIN "${WORK}/a")
  # A data "-" does not read through the context: as an operand it is
  # refused, in a list or a checksum list per entry, and the files beside
  # it still read through the context.
  expect_refused("${SUM}" "--arena with a '-' operand" 2
    "--arena applies to files" ARGS --arena 16 big -)
  file(WRITE "${WORK}/dashlist" "big\n-\n")
  run_sum(out r ERR_VAR err ARGS -v --arena 16 --window 1 --files-from dashlist)
  if(NOT r EQUAL 1 OR NOT out STREQUAL want
     OR NOT err MATCHES "dashlist:2: '-' cannot be read: --arena applies to files"
     OR NOT err MATCHES "batched over one context: 16 windows of 1 MiB")
    message(FATAL_ERROR "--arena, '-' in a list (exit ${r}): ${out} ${err}")
  endif()
  if(PYTHON)
    execute_process(COMMAND "${PYTHON}" -c
      "import sys; open(sys.argv[1], 'wb').write(b'big\\0-\\0')"
      "${WORK}/dashlist0" RESULT_VARIABLE pr)
    run_sum(out r ERR_VAR err ARGS -v --arena 16 --window 1 --files0-from dashlist0)
    if(NOT pr EQUAL 0 OR NOT r EQUAL 1 OR NOT out STREQUAL want
       OR NOT err MATCHES "dashlist0:2: '-' cannot be read: --arena applies to files"
       OR NOT err MATCHES "batched over one context: 16 windows of 1 MiB")
      message(FATAL_ERROR "--arena, '-' in a NUL list (exit ${r}): ${out} ${err}")
    endif()
  endif()
  string(REGEX REPLACE "  big" "  -" dash_sum "${want}")
  file(WRITE "${WORK}/dashsums" "${want}${dash_sum}")
  run_sum(out r ERR_VAR err ARGS -v --arena 16 --window 1 --check dashsums)
  if(NOT r EQUAL 1 OR NOT out MATCHES "^big: OK\r?\n-: FAILED open or read\r?\n$"
     OR NOT err MATCHES "-: --arena applies to files"
     OR NOT err MATCHES "batched over one context: 16 windows of 1 MiB")
    message(FATAL_ERROR "--arena, '-' in a checksum list (exit ${r}): ${out} ${err}")
  endif()
  # A checksum list on standard input, named or implicit, reads its files
  # through the context.
  file(WRITE "${WORK}/sums" "${want}")
  foreach(list "--check;-" "--check")
    run_sum(out r ERR_VAR err ARGS -v --arena 16 --window 1 ${list} STDIN "${WORK}/sums")
    if(NOT r EQUAL 0 OR NOT out MATCHES "^big: OK\r?\n$"
       OR NOT err MATCHES "batched over one context: 16 windows of 1 MiB")
      message(FATAL_ERROR "--arena with ${list} on stdin (exit ${r}): ${out} ${err}")
    endif()
  endforeach()
  foreach(flag --no-async --diag --raw)
    expect_refused("${SUM}" "--arena with ${flag}" 2 "excludes"
      ARGS --arena 16 ${flag} big)
  endforeach()

elseif(CASE STREQUAL "utf8_names")
  # A name no single-byte code page holds (Greek, Latin-1, CJK), given on
  # the command line, opens and comes back in the digest line as its
  # UTF-8 bytes, on the sequential and the batched path; the list so
  # written verifies. On Windows this takes the tools' UTF-8 process code
  # page: under an ANSI one the name reaches the tool lossy, and what it
  # prints is not UTF-8. The output goes to a file and is compared as
  # bytes, so no decoding stands between the tool and the check.
  set(name "Ω-é-文.bin")
  file(WRITE "${WORK}/${name}" "content of a UTF-8 name")
  file(WRITE "${WORK}/plain.bin" "content of a UTF-8 name")
  run_sum(ref res ARGS plain.bin)
  string(SUBSTRING "${ref}" 0 64 hex)
  if(NOT res EQUAL 0 OR NOT hex MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "hashing the ASCII name failed (rc=${res}): ${ref}")
  endif()
  string(HEX "${hex}  ${name}\n${hex}  plain.bin\n" expect)
  foreach(threads 1 4)
    execute_process(
      COMMAND ${EMULATOR} "${SUM}" --threads ${threads} "${name}" plain.bin
      WORKING_DIRECTORY "${WORK}"
      OUTPUT_FILE "${WORK}/sums${threads}"
      ERROR_VARIABLE err
      RESULT_VARIABLE res
      ENCODING UTF-8)
    file(READ "${WORK}/sums${threads}" got HEX)
    if(NOT res EQUAL 0 OR NOT got STREQUAL expect)
      file(READ "${WORK}/sums${threads}" text)
      message(FATAL_ERROR "--threads ${threads}: the UTF-8 name did not "
                          "hash or print as written (rc=${res}): ${text} ${err}\n"
                          "bytes ${got}\nwanted ${expect}")
    endif()
    run_sum(out res ERR_VAR err ARGS --threads ${threads} --check sums${threads})
    if(NOT res EQUAL 0 OR NOT out STREQUAL "${name}: OK\nplain.bin: OK\n")
      message(FATAL_ERROR "--threads ${threads}: the list written with the "
                          "UTF-8 name did not verify (rc=${res}): ${out} ${err}")
    endif()
  endforeach()

elseif(CASE STREQUAL "check_utf8_list")
  # A UTF-8 list, as written on Linux, names a file outside the ANSI code
  # page: it verifies from a file and from standard input, alone (the
  # sequential path) and beside a second file (the batched path), and the
  # OK lines carry the name as written.
  set(name "Ω-é-文.bin")
  file(WRITE "${WORK}/${name}" "content of a UTF-8 name")
  file(WRITE "${WORK}/plain.bin" "content of a UTF-8 name")
  run_sum(ref res ARGS plain.bin)
  string(SUBSTRING "${ref}" 0 64 hex)
  if(NOT res EQUAL 0 OR NOT hex MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "hashing the ASCII name failed (rc=${res}): ${ref}")
  endif()
  file(WRITE "${WORK}/one" "${hex}  ${name}\n")
  file(WRITE "${WORK}/two" "${hex}  ${name}\n${hex}  plain.bin\n")
  run_sum(out1 res1 ERR_VAR err1 ARGS --check one)
  run_sum(out2 res2 ERR_VAR err2 ARGS --check - STDIN "${WORK}/one")
  run_sum(out3 res3 ERR_VAR err3 ARGS --check two)
  run_sum(out4 res4 ERR_VAR err4 ARGS --check - STDIN "${WORK}/two")
  run_sum(out5 res5 ERR_VAR err5 ARGS --threads 1 --check two)
  foreach(i 1 2 3 4 5)
    if(i LESS 3)
      set(expect "${name}: OK\n")
    else()
      set(expect "${name}: OK\nplain.bin: OK\n")
    endif()
    if(NOT res${i} EQUAL 0 OR NOT out${i} STREQUAL expect)
      message(FATAL_ERROR "UTF-8 list run ${i} failed (rc=${res${i}}): ${out${i}} ${err${i}}")
    endif()
  endforeach()

elseif(CASE STREQUAL "gen_utf8_names")
  # blake3ppgen opens a name outside the ANSI code page given to
  # --seed-file and to --output, on the pipelined and the sequential
  # file sink, and writes what it writes for an ASCII name.
  set(name "Ω-é-文")
  file(WRITE "${WORK}/${name}.seed" "seed of a UTF-8 name")
  file(WRITE "${WORK}/plain.seed" "seed of a UTF-8 name")
  run_gen(ARGS --seed-file plain.seed
    --length 100003 --threads 1
    WORKING_DIRECTORY "${WORK}"
    OUTPUT_FILE "${WORK}/plain.out" RESULT_VARIABLE r0)
  foreach(threads 1 4)
    run_gen(ARGS --seed-file "${name}.seed"
      --length 100003 --threads ${threads} --output "${name}.${threads}"
      WORKING_DIRECTORY "${WORK}"
      ERROR_VARIABLE err RESULT_VARIABLE res ENCODING UTF-8)
    execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files
      "${WORK}/plain.out" "${WORK}/${name}.${threads}" RESULT_VARIABLE same)
    if(NOT r0 EQUAL 0 OR NOT res EQUAL 0 OR NOT same EQUAL 0)
      message(FATAL_ERROR "--threads ${threads}: gen over UTF-8 names "
                          "failed or diverged (rc=${r0}, ${res}): ${err}")
    endif()
  endforeach()

elseif(CASE STREQUAL "length_prefix")
  # Extended output: the 32-byte digest is the prefix of any longer output.
  file(WRITE "${WORK}/f" "extended output prefix property")
  run_sum(short res ARGS --length 32 f)
  run_sum(long res2 ARGS --length 64 f)
  string(SUBSTRING "${short}" 0 64 short_hex)
  string(SUBSTRING "${long}" 0 64 long_prefix)
  if(NOT res EQUAL 0 OR NOT res2 EQUAL 0 OR NOT short_hex STREQUAL long_prefix)
    message(FATAL_ERROR "--length 64 does not extend --length 32")
  endif()

elseif(CASE STREQUAL "keyed_roundtrip")
  # Key as 64 hex chars; keyed sums verify only with the same key.
  file(WRITE "${WORK}/key"
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef")
  file(WRITE "${WORK}/f" "authenticated payload")
  run_sum(sums res ARGS --keyed key f)
  file(WRITE "${WORK}/sums" "${sums}")
  run_sum(out res2 ARGS --keyed key --check sums)
  if(NOT res EQUAL 0 OR NOT res2 EQUAL 0)
    message(FATAL_ERROR "keyed round trip failed: ${out}")
  endif()
  run_sum(out res3 ARGS --check sums)  # without the key: must FAIL
  if(res3 EQUAL 0)
    message(FATAL_ERROR "unkeyed --check accepted a keyed sum")
  endif()

elseif(CASE STREQUAL "derive_key")
  # Different contexts must derive different digests from the same data.
  file(WRITE "${WORK}/f" "master key material")
  run_sum(a res ARGS --derive-key "ctx one" f)
  run_sum(b res2 ARGS --derive-key "ctx two" f)
  if(NOT res EQUAL 0 OR NOT res2 EQUAL 0 OR a STREQUAL b)
    message(FATAL_ERROR "derive-key contexts not domain-separated")
  endif()

elseif(CASE STREQUAL "gen_deterministic")
  # The stream for a seed is BLAKE3's extended output of the seed's bytes.
  # The expected value comes from the upstream C implementation (BLAKE3
  # 1.8.6, portable build): blake3_hasher_update("smoke") and 64 bytes of
  # blake3_hasher_finalize().
  run_gen(ARGS --seed smoke --length 64 --hex
    OUTPUT_VARIABLE a RESULT_VARIABLE r1)
  if(NOT r1 EQUAL 0 OR NOT a MATCHES
     "^1a33b06ea45e7012643bbdb22e58add6a60b2b2028c23e1e73b36e9b3cfa12acb57e5ab2bc4639398a0954d02d4749389ec0c3b05089ae199cf2890fd15e8367\r?\n$")
    message(FATAL_ERROR "gen --seed smoke differs from upstream BLAKE3: ${a}")
  endif()
  # Cross-check the tools: gen of the empty seed at length 32 IS the
  # blake3 digest of empty input.
  run_gen(ARGS --length 32 --hex
    OUTPUT_VARIABLE g RESULT_VARIABLE r3)
  if(NOT r3 EQUAL 0 OR NOT g MATCHES
     "^af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262\r?\n$")
    message(FATAL_ERROR "gen of empty seed != blake3 of empty input: ${g}")
  endif()

elseif(CASE STREQUAL "gen_verify")
  # --verify compares a file with the stream from --seek on. Here the
  # file holds 5 MiB + 7 bytes of it and then another seed's bytes, so
  # the first difference is past the first 4 MiB chunk; a --length the
  # file is shorter or longer than fails too, on the parallel and the
  # sequential fill.
  run_gen(ARGS --seed v --seek 100 --length 5242887 --output "${WORK}/head"
    RESULT_VARIABLE r1)
  run_gen(ARGS --seed w --length 4194297 --output "${WORK}/tail"
    RESULT_VARIABLE r2)
  run_gen(ARGS --seed v --seek 100 --length 9M --output "${WORK}/good"
    RESULT_VARIABLE r3)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E cat "${WORK}/head" "${WORK}/tail"
    OUTPUT_FILE "${WORK}/bad" RESULT_VARIABLE r4)
  if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT r3 EQUAL 0 OR NOT r4 EQUAL 0)
    message(FATAL_ERROR "gen_verify: writing the files failed")
  endif()
  foreach(threads 4 1)
    set(t --threads ${threads})
    foreach(len "" "--length;9M")
      run_gen(ARGS ${t} --seed v --seek 100 ${len} --verify good
        WORKING_DIRECTORY "${WORK}" OUTPUT_VARIABLE out RESULT_VARIABLE r)
      if(NOT r EQUAL 0 OR NOT out MATCHES "^good: OK\r?\n$")
        message(FATAL_ERROR "--verify of a good file (${t} ${len}): exit ${r}: ${out}")
      endif()
    endforeach()
    run_gen(ARGS ${t} --seed v --seek 100 --verify bad
      WORKING_DIRECTORY "${WORK}" OUTPUT_VARIABLE out RESULT_VARIABLE r)
    if(NOT r EQUAL 1 OR NOT out MATCHES
       "^bad: FAILED at offset 5242887 \\(stream offset 5242987\\)\r?\n$")
      message(FATAL_ERROR "--verify of a bad file (${t}): exit ${r}: ${out}")
    endif()
  endforeach()
  run_gen(ARGS --seed v --seek 100 --length 10M --verify good
    WORKING_DIRECTORY "${WORK}" OUTPUT_VARIABLE out RESULT_VARIABLE r)
  if(NOT r EQUAL 1 OR NOT out MATCHES "^good: FAILED, ends at offset 9437184 of 10485760\r?\n$")
    message(FATAL_ERROR "--verify of a short file: exit ${r}: ${out}")
  endif()
  run_gen(ARGS --seed v --seek 100 --length 8M --verify good
    WORKING_DIRECTORY "${WORK}" OUTPUT_VARIABLE out RESULT_VARIABLE r)
  if(NOT r EQUAL 1 OR NOT out MATCHES "^good: FAILED, longer than 8388608 bytes\r?\n$")
    message(FATAL_ERROR "--verify of a long file: exit ${r}: ${out}")
  endif()
  expect_refused("${GEN}" "--verify of a file that is not there" 1
    "nofile: cannot read" ARGS --seed v --verify "${WORK}/nofile")
  expect_refused("${GEN}" "--verify with --length inf" 2
    "--verify needs a finite --length" ARGS --seed v --length inf --verify "${WORK}/good")
  expect_refused("${GEN}" "--verify with --output" 2 "excludes"
    ARGS --seed v --length 1 --output "${WORK}/o" --verify "${WORK}/good")
  expect_refused("${GEN}" "--verify with --hex" 2 "excludes"
    ARGS --seed v --hex --verify "${WORK}/good")

elseif(CASE STREQUAL "gen_seek")
  # O(1) seek: a slice at an offset equals that region of the full stream.
  run_gen(ARGS --seed smoke --length 148 --hex
    OUTPUT_VARIABLE full RESULT_VARIABLE r1)
  run_gen(ARGS --seed smoke --seek 100 --length 48 --hex
    OUTPUT_VARIABLE slice RESULT_VARIABLE r2)
  string(SUBSTRING "${full}" 200 96 expected)  # bytes 100..148 as hex
  string(SUBSTRING "${slice}" 0 96 got)
  if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT expected STREQUAL got)
    message(FATAL_ERROR "seeked slice diverges from the stream")
  endif()

elseif(CASE STREQUAL "gen_threads")
  run_gen(ARGS --seed t --length 20000000 --threads 1
    OUTPUT_FILE "${WORK}/one" RESULT_VARIABLE r1)
  run_gen(ARGS --seed t --length 20000000 --threads 4
    OUTPUT_FILE "${WORK}/four" RESULT_VARIABLE r2)
  execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files
    "${WORK}/one" "${WORK}/four" RESULT_VARIABLE same)
  if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT same EQUAL 0)
    message(FATAL_ERROR "threaded generation diverges from sequential")
  endif()

elseif(CASE STREQUAL "gen_short_buffer")
  # The stdout buffer holds what --length asks for, not one segment per
  # thread: 64 bytes on 1024 threads must not take 4 GiB, and on a 32-bit
  # target the uncapped product wrapped to an empty buffer that wrote
  # nothing for ever. On Linux the run gets an address space too small
  # for the old buffer, so that regression fails instead of allocating.
  # A sanitizer's shadow memory and an emulator (node reserves the wasm
  # heap and its guard regions up front) need more than that, so those
  # lanes run it without the limit.
  set(limit "")
  if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND NOT SANITIZED AND NOT EMULATOR)
    find_program(PRLIMIT prlimit)
    if(PRLIMIT)
      set(limit "${PRLIMIT}" --as=3221225472 --)
    endif()
  endif()
  execute_process(
    COMMAND ${limit} ${EMULATOR} "${GEN}" --seed t --length 64 --threads 1024
    OUTPUT_FILE "${WORK}/short" ERROR_VARIABLE err RESULT_VARIABLE r)
  file(SIZE "${WORK}/short" n)
  if(NOT r EQUAL 0 OR NOT n EQUAL 64)
    message(FATAL_ERROR "--length 64 --threads 1024: exit ${r}, ${n} bytes: ${err}")
  endif()

elseif(CASE STREQUAL "sum_alloc_failure")
  # A batch whose arena cannot be allocated: at least four 1 GiB windows
  # in an address space of 2 GiB. The failure comes after the engine is built,
  # so it is the run's (exit 1, not the usage status), it is reported
  # rather than aborting the process, and the trace is still written.
  # Linux only, where prlimit sets the limit; a sanitizer or an emulator
  # needs more address space than that to start at all.
  if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" OR SANITIZED OR EMULATOR)
    message(STATUS "skipped: needs prlimit on a native, unsanitized Linux build")
    return()
  endif()
  find_program(PRLIMIT prlimit)
  if(NOT PRLIMIT)
    message(STATUS "skipped: no prlimit")
    return()
  endif()
  file(WRITE "${WORK}/a" "a\n")
  file(WRITE "${WORK}/b" "b\n")
  execute_process(
    COMMAND "${PRLIMIT}" --as=2147483648 -- "${SUM}" --threads 4 --window 1024
      --trace "${WORK}/trace.json" a b
    WORKING_DIRECTORY "${WORK}"
    OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE r)
  set(traced NO)
  if(EXISTS "${WORK}/trace.json")
    set(traced YES)
  endif()
  if(NOT r STREQUAL "1" OR NOT err MATCHES "bad_alloc" OR NOT traced)
    message(FATAL_ERROR "an arena that cannot be allocated: exit ${r}, "
      "trace written: ${traced}, stderr: ${err}")
  endif()

elseif(CASE STREQUAL "sum_batch_release")
  # A batch releases each file's digest once it is reported. 1024 files at
  # --length 1 MiB are 2 GiB of hex, which does not fit the 2 GiB address
  # space this run gets if every reported line is kept to the end. Linux
  # only, for the same reasons as sum_alloc_failure.
  if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" OR SANITIZED OR EMULATOR)
    message(STATUS "skipped: needs prlimit on a native, unsanitized Linux build")
    return()
  endif()
  find_program(PRLIMIT prlimit)
  if(NOT PRLIMIT)
    message(STATUS "skipped: no prlimit")
    return()
  endif()
  set(names "")
  foreach(i RANGE 1 1024)
    file(WRITE "${WORK}/f${i}" "${i}\n")
    list(APPEND names "f${i}")
  endforeach()
  execute_process(
    COMMAND "${PRLIMIT}" --as=2147483648 -- "${SUM}" --threads 4
      --length 1048576 ${names}
    WORKING_DIRECTORY "${WORK}"
    OUTPUT_FILE /dev/null ERROR_VARIABLE err RESULT_VARIABLE r)
  if(NOT r EQUAL 0)
    message(FATAL_ERROR "1024 files at --length 1 MiB in 2 GiB: exit ${r}: ${err}")
  endif()

elseif(CASE STREQUAL "batch_boundary")
  # More files than one batch takes (batch_max_entries, 4096): the lines
  # across the boundary come out in input order and match the per-file
  # path, and --check counts across it. The names are five characters, so
  # the command line stays under Windows' 32 KiB.
  set(names "")
  foreach(i RANGE 1000 5099)
    file(WRITE "${WORK}/f${i}" "${i}\n")
    list(APPEND names "f${i}")
  endforeach()
  run_sum(batched r1 ARGS ${names})
  run_sum(single r2 ARGS --threads 1 ${names})
  if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT batched STREQUAL single)
    message(FATAL_ERROR "4100 files: batched (exit ${r1}) and per-file "
            "(exit ${r2}) output differ")
  endif()
  string(REGEX MATCHALL "\n" lines "${batched}")
  list(LENGTH lines n)
  if(NOT n EQUAL 4100)
    message(FATAL_ERROR "4100 files printed ${n} lines")
  endif()
  # The same names from a list, read a batch at a time.
  list(JOIN names "\n" body)
  file(WRITE "${WORK}/names" "${body}\n")
  run_sum(listed r3 ARGS --files-from names)
  if(NOT r3 EQUAL 0 OR NOT listed STREQUAL batched)
    message(FATAL_ERROR "4100 names from --files-from (exit ${r3}) differ")
  endif()
  # The list again, with a malformed line and a wrong digest past the
  # first batch: f5098's line carries f5099's digest.
  string(REGEX MATCH "([0-9a-f]+)  f5099\r?\n" m "${batched}")
  set(other "${CMAKE_MATCH_1}")
  string(REGEX REPLACE "[0-9a-f]+  f5098\r?\n" "not a checksum line\n${other}  f5098\n"
         list "${batched}")
  file(WRITE "${WORK}/list" "${list}")
  run_sum(out r ARGS --check list ERR_VAR err)
  string(REGEX MATCHALL ": OK\r?\n" ok "${out}")
  list(LENGTH ok n_ok)
  if(NOT r EQUAL 1 OR NOT n_ok EQUAL 4099
     OR NOT out MATCHES "f5098: FAILED\r?\n"
     OR NOT err MATCHES "list:4099: malformed line"
     OR NOT err MATCHES "1 line is improperly formatted"
     OR NOT err MATCHES "1 computed checksum did NOT match")
    message(FATAL_ERROR "--check over 4100 entries: exit ${r}, ${n_ok} OK; "
            "stderr: ${err}")
  endif()

elseif(CASE STREQUAL "trace_write_failure")
  # A trace that cannot be written is reported and fails the run, also
  # when it is small enough that nothing reaches the file before the
  # stream is closed. /dev/full accepts the open and refuses every write.
  if(NOT EXISTS /dev/full)
    message(STATUS "skipped: no /dev/full")
    return()
  endif()
  file(WRITE "${WORK}/a" "a\n")
  execute_process(COMMAND ${EMULATOR} "${SUM}" --threads ${SMOKE_THREADS} --trace /dev/full a
    WORKING_DIRECTORY "${WORK}" OUTPUT_QUIET ERROR_VARIABLE err RESULT_VARIABLE r)
  if(r EQUAL 0 OR NOT err MATCHES "could not write /dev/full")
    message(FATAL_ERROR "blake3ppsum --trace /dev/full: exit ${r}: ${err}")
  endif()
  run_gen(ARGS --seed t --length 64 --threads 4 --output a2
      --trace /dev/full
    WORKING_DIRECTORY "${WORK}" OUTPUT_QUIET ERROR_VARIABLE err RESULT_VARIABLE r)
  if(r EQUAL 0 OR NOT err MATCHES "/dev/full")
    message(FATAL_ERROR "blake3ppgen --trace /dev/full: exit ${r}: ${err}")
  endif()

elseif(CASE STREQUAL "gen_seed_file")
  # --seed-file streams through the library's file pipeline: a seed
  # spanning several windows must hash identically sequentially and
  # multi-core, and cross-checks against blake3ppsum's extended output of
  # the same file (gen's stream IS that XOF).
  run_gen(ARGS --seed material --length 20000000
    OUTPUT_FILE "${WORK}/seed" RESULT_VARIABLE r0)
  run_gen(ARGS --seed-file "${WORK}/seed" --length 4000000 --threads 1
    OUTPUT_FILE "${WORK}/one" RESULT_VARIABLE r1)
  run_gen(ARGS --seed-file "${WORK}/seed" --length 4000000 --threads 4
    OUTPUT_FILE "${WORK}/four" RESULT_VARIABLE r2)
  execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files
    "${WORK}/one" "${WORK}/four" RESULT_VARIABLE same)
  if(NOT r0 EQUAL 0 OR NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT same EQUAL 0)
    message(FATAL_ERROR "seed-file ingestion diverges between 1 and 4 threads")
  endif()
  run_gen(ARGS --seed-file "${WORK}/seed" --length 64 --hex --threads 4
    OUTPUT_VARIABLE g RESULT_VARIABLE r3)
  execute_process(COMMAND ${EMULATOR} "${SUM}" --threads ${SMOKE_THREADS} --length 64 "${WORK}/seed"
    OUTPUT_VARIABLE s RESULT_VARIABLE r4)
  string(SUBSTRING "${g}" 0 128 g)
  string(SUBSTRING "${s}" 0 128 s)
  if(NOT r3 EQUAL 0 OR NOT r4 EQUAL 0 OR NOT g STREQUAL s)
    message(FATAL_ERROR "gen --seed-file stream != blake3ppsum --length 64 of the seed")
  endif()

elseif(CASE STREQUAL "gen_output")
  # --output (direct async I/O when available) must be byte-identical to
  # the stdout stream on both of its paths: one thread writes through the
  # sequential writer, more than one through the pipeline. Odd length:
  # exercises the unaligned-tail path and the preallocate-then-trim size
  # logic.
  run_gen(ARGS --seed o --length 20000003
    OUTPUT_FILE "${WORK}/stdout_stream" RESULT_VARIABLE r1)
  run_gen(ARGS --seed o --length 20000003
    --output "${WORK}/sequential" --threads 1 RESULT_VARIABLE r2)
  run_gen(ARGS --seed o --length 20000003
    --output "${WORK}/pipelined" --threads 4 RESULT_VARIABLE r3)
  execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files
    "${WORK}/stdout_stream" "${WORK}/sequential" RESULT_VARIABLE same1)
  execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files
    "${WORK}/stdout_stream" "${WORK}/pipelined" RESULT_VARIABLE same2)
  if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT r3 EQUAL 0
     OR NOT same1 EQUAL 0 OR NOT same2 EQUAL 0)
    message(FATAL_ERROR "--output file diverges from the stdout stream")
  endif()

elseif(CASE STREQUAL "sum_errors")
  # The failure paths: a missing input, a --check list with comments,
  # a malformed line and a missing file, a missing list, and the usage
  # errors, which exit 2 whether the tool or its option parser finds
  # them.
  expect_refused("${SUM}" "a missing input" 1 "blake3ppsum: missing.bin: "
    ARGS missing.bin)
  file(WRITE "${WORK}/f" "hello blake3pp")
  run_sum(sums res ARGS f)
  if(NOT res EQUAL 0)
    message(FATAL_ERROR "hashing failed (rc=${res})")
  endif()
  string(REPEAT "0" 64 zeros)
  file(WRITE "${WORK}/list" "# a comment\n\n${sums}abc f\n${zeros}  nofile\n")
  run_sum(out res ARGS --check list)
  if(NOT res EQUAL 1 OR NOT out MATCHES "f: OK" OR NOT out MATCHES "FAILED open or read")
    message(FATAL_ERROR "--check did not report the bad lines (rc=${res}): ${out}")
  endif()
  expect_refused("${SUM}" "--check of a missing list" 1
    "blake3ppsum: nolist: cannot open" ARGS --check nolist)
  expect_refused("${SUM}" "key and data both on stdin" 2
    "with the key on stdin, data must come from files"
    ARGS --keyed - - STDIN "${WORK}/f")
  expect_refused("${SUM}" "an unknown option" 2 "--bogus" ARGS --bogus f)
  expect_refused("${SUM}" "--trace-agents without --trace" 2
    "--trace-agents requires --trace" ARGS --trace-agents f)
  expect_refused("${SUM}" "--keyed with --derive-key" 2
    "--keyed excludes --derive-key" ARGS --keyed k --derive-key c f)
  expect_refused("${SUM}" "--threads 0" 2 "--threads: must be at least 1"
    ARGS --threads 0 f)

elseif(CASE STREQUAL "key_forms")
  # A 32-byte raw key equals its 64-hex spelling; the key may come from
  # stdin; keyed and derived digests of a large file (the parallel path)
  # equal their single-threaded ones.
  file(WRITE "${WORK}/rawkey" "0123456789abcdef0123456789abcdef")
  file(WRITE "${WORK}/hexkey"
    "3031323334353637383961626364656630313233343536373839616263646566")
  file(WRITE "${WORK}/f" "keyed payload")
  run_sum(a r1 ARGS --keyed rawkey f)
  run_sum(b r2 ARGS --keyed hexkey f)
  run_sum(c r3 ARGS --keyed - f STDIN "${WORK}/hexkey")
  if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT r3 EQUAL 0
     OR NOT a STREQUAL b OR NOT a STREQUAL c)
    message(FATAL_ERROR "key forms disagree: raw=${a} hex=${b} stdin=${c}")
  endif()
  # On stdin the key is read to the end: trailing whitespace, a tab
  # included, is dropped, and anything after it makes the input no key,
  # however far past the hex it starts.
  file(READ "${WORK}/hexkey" hex)
  file(WRITE "${WORK}/key-tab" "${hex}\t\n")
  file(WRITE "${WORK}/key-trailer" "${hex}    x")
  run_sum(t rt ARGS --keyed - f STDIN "${WORK}/key-tab")
  run_sum(x rx ARGS --keyed - f STDIN "${WORK}/key-trailer")
  if(NOT rt EQUAL 0 OR NOT t STREQUAL a)
    message(FATAL_ERROR "a stdin key ending in a tab was not taken: rc=${rt} ${t}")
  endif()
  if(rx EQUAL 0)
    message(FATAL_ERROR "a stdin key followed by four spaces and a byte was accepted: ${x}")
  endif()
  run_gen(ARGS --seed k --length 20000000
    OUTPUT_FILE "${WORK}/big" RESULT_VARIABLE rg)
  run_sum(p1 s1 ARGS --keyed hexkey big)
  run_sum(p2 s2 ARGS --keyed hexkey --threads 1 big)
  run_sum(d1 s3 ARGS --derive-key ctx big)
  run_sum(d2 s4 ARGS --derive-key ctx --threads 1 big)
  if(NOT rg EQUAL 0 OR NOT s1 EQUAL 0 OR NOT s2 EQUAL 0 OR NOT s3 EQUAL 0
     OR NOT s4 EQUAL 0 OR NOT p1 STREQUAL p2 OR NOT d1 STREQUAL d2)
    message(FATAL_ERROR "keyed/derived parallel path diverges from sequential")
  endif()

elseif(CASE STREQUAL "gen_errors")
  # Size parsing (suffixes, a bad suffix, garbage), an infinite --seek, a
  # missing seed file and an unwritable --output all fail cleanly; 1K
  # means 1024.
  run_gen(ARGS --seed s --length 1K --hex
    OUTPUT_VARIABLE a RESULT_VARIABLE r1)
  run_gen(ARGS --seed s --length 1024 --hex
    OUTPUT_VARIABLE b RESULT_VARIABLE r2)
  if(NOT r1 EQUAL 0 OR NOT r2 EQUAL 0 OR NOT a STREQUAL b)
    message(FATAL_ERROR "--length 1K is not 1024 bytes")
  endif()
  # Each refused for its own reason, and before any output: the tool's
  # usage errors exit 2, those of the option parser too, and an output
  # that cannot be opened 1. A negative size is refused rather than taken
  # as 2^64-1 bytes, and a suffix whose multiplication overflows 64 bits,
  # or a --window whose byte count overflows size_t, is refused too.
  expect_refused("${GEN}" "a bad size suffix" 2 "size: unknown unit suffix"
    ARGS --seed s --length 12X)
  expect_refused("${GEN}" "a size that is not a number" 2 "size: malformed size"
    ARGS --seed s --length abc)
  expect_refused("${GEN}" "an infinite --seek" 2 "--seek: must be finite"
    ARGS --seed s --length 16 --seek inf)
  expect_refused("${GEN}" "a missing seed file" 2 "blake3ppgen: .*nope"
    ARGS --seed-file "${WORK}/nope" --length 16)
  expect_refused("${GEN}" "an unwritable --output" 1
    "blake3ppgen: (open|CreateFileW): "
    ARGS --seed s --length 16 --output "${WORK}/no/such/dir/out")
  expect_refused("${GEN}" "a negative size" 2 "size: malformed size"
    ARGS --seed s --length -1)
  expect_refused("${GEN}" "a size past 64 bits" 2 "size: too large"
    ARGS --seed s --length 16777216T)
  expect_refused("${GEN}" "a negative --seek" 2 "size: malformed size"
    ARGS --seed s --seek -5)
  expect_refused("${GEN}" "a --window past size_t" 2
    "--window: must be a positive number of MiB"
    ARGS --seed s --length 16 --output "${WORK}/window.bin"
         --window 17592186044416)
  # --window counts MiB from 1: 0 is refused by the option's validator,
  # not taken as the default.
  expect_refused("${GEN}" "--window 0" 2
    "--window: must be a positive number of MiB"
    ARGS --seed s --length 16 --output "${WORK}/w0.bin" --window 0)

elseif(CASE STREQUAL "engines")
  # The engine introspection, end to end. --version prints the list the
  # library derives from its own degradation ladder; the --no-async help
  # text is built from that list by b3tool::no_async_note(). The two must
  # agree, so a new engine cannot leave the help text behind.
  run_sum(ver res ARGS --version)
  if(NOT res EQUAL 0)
    message(FATAL_ERROR "--version failed (rc=${res}): ${ver}")
  endif()
  if(NOT ver MATCHES "io engines:([^\n]*)\\(auto -> ([a-z0-9_]+)\\)")
    message(FATAL_ERROR "--version prints no io engines line:\n${ver}")
  endif()
  set(engines_line "${CMAKE_MATCH_1}")
  set(auto_engine "${CMAKE_MATCH_2}")
  string(REPLACE "[no os support]" " " engines_plain "${engines_line}")
  string(REGEX MATCHALL "[a-z0-9_]+" engine_list "${engines_plain}")
  if(engine_list STREQUAL "")
    message(FATAL_ERROR "io engines line names nothing: ${engines_line}")
  endif()
  # What auto resolves to has to be one of them, and has to be one the
  # machine grants.
  if(NOT auto_engine IN_LIST engine_list)
    message(FATAL_ERROR "auto -> ${auto_engine}, not in ${engine_list}")
  endif()
  if(engines_line MATCHES "${auto_engine}\\[no os support\\]")
    message(FATAL_ERROR "auto -> ${auto_engine}, reported unsupported")
  endif()
  # The last engine is the synchronous rung everything degrades to, and
  # no kernel refuses it.
  list(GET engine_list -1 floor_engine)
  if(engines_line MATCHES "${floor_engine}\\[no os support\\]")
    message(FATAL_ERROR "the floor ${floor_engine} is reported unsupported")
  endif()

  # The async engines are the ones above the first synchronous rung
  # (src/io/io_engines.cpp static_asserts that nothing async sits below
  # one). These three spellings are the whole of the synchronous side;
  # tests/io.cpp holds the same three against is_async().
  set(sync_names pread readfile stdio)
  set(expect_async "")
  foreach(e IN LISTS engine_list)
    if(e IN_LIST sync_names)
      break()
    endif()
    list(APPEND expect_async "${e}")
  endforeach()

  run_sum(help res ARGS --help)
  if(NOT res EQUAL 0)
    message(FATAL_ERROR "--help failed (rc=${res}): ${help}")
  endif()
  if(NOT help MATCHES "\\(no ([a-z0-9_/-]+) queue\\)")
    message(FATAL_ERROR "--no-async help names no engines:\n${help}")
  endif()
  string(REPLACE "/" ";" note_names "${CMAKE_MATCH_1}")
  if(expect_async STREQUAL "")
    # No async engine in this build: the note says so in those words.
    if(NOT note_names STREQUAL "async")
      message(FATAL_ERROR "no async engine compiled, but --no-async says "
                          "'${note_names}'")
    endif()
  elseif(NOT note_names STREQUAL "${expect_async}")
    message(FATAL_ERROR "--no-async names '${note_names}', the build carries "
                        "'${expect_async}'")
  endif()

  # The generator says the same thing in the write spellings, which
  # differ for exactly one engine ("gcd-write").
  run_gen(ARGS --help
    OUTPUT_VARIABLE gen_help ERROR_VARIABLE gen_err RESULT_VARIABLE res)
  if(NOT gen_help MATCHES "\\(no ([a-z0-9_/-]+) queue\\)")
    message(FATAL_ERROR "gen --no-async names no engines:\n${gen_help}")
  endif()
  string(REPLACE "/" ";" gen_names "${CMAKE_MATCH_1}")
  set(gen_read "")
  foreach(n IN LISTS gen_names)
    string(REGEX REPLACE "-write$" "" n "${n}")
    list(APPEND gen_read "${n}")
  endforeach()
  if(NOT expect_async STREQUAL "" AND NOT gen_read STREQUAL "${expect_async}")
    message(FATAL_ERROR "gen --no-async names '${gen_names}', the build "
                        "carries '${expect_async}'")
  endif()

else()
  message(FATAL_ERROR "unknown CASE '${CASE}'")
endif()
