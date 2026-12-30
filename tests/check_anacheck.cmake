# anacheck on synthetic fw-acap-capture --raw dumps with known faults (test_marvin_anacap --write-dump):
# acap PAL 2 s: 3 LONG lines, 1 CLK record, a one-frame sync loss, 1 lost packet; araw PAL 2 s
# (coded, C first on VPO): 1 SLIP, 1 LONG, 1 CLK record, 1 lost packet. anacheck's --eq / --max
# criteria must hold (exit 0).
file(MAKE_DIRECTORY "${OUT}")
foreach(spec "acap;pal;2" "araw;pal;2" "acap;ntsc;2")
    list(GET spec 0 mode)
    list(GET spec 1 std)
    list(GET spec 2 secs)
    set(dump "${OUT}/${mode}-${std}.bin")
    execute_process(COMMAND "${GEN}" --write-dump "${dump}" ${mode} ${std} ${secs} RESULT_VARIABLE rc OUTPUT_VARIABLE o)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "test_marvin_anacap --write-dump ${mode} ${std} failed: ${o}")
    endif()
    if(mode STREQUAL "acap")
        set(crit --eq long=3 --eq clk=1 --eq sync_losses=1 --eq packets_lost=1 --eq spf_bad=0 --eq spf5_bad=0
                 --eq fields_odd=0 --eq audio_jumps=0 --eq slips=0 --max audio_fill=8)
    else()
        set(crit --eq slips=1 --eq raw_long=1 --eq clk=1 --eq packets_lost=1 --eq phase_changes=0
                 --eq pairs_per_sample=281.25 --eq audio_jumps=0)
    endif()
    execute_process(COMMAND "${CHECK}" --std ${std} --minutes ${crit} "${dump}" RESULT_VARIABLE rc OUTPUT_VARIABLE o
                    ERROR_VARIABLE e)
    message("${o}${e}")
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "anacheck ${mode} ${std}: criteria failed (exit ${rc})")
    endif()
endforeach()
