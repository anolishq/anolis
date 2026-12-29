# `anolis-runtime --dump-node-model` prints the committed node model and nothing
# else, or, built without automation, refuses (#817).
execute_process(
    COMMAND "${RUNTIME}" --dump-node-model
    OUTPUT_VARIABLE dumped
    ERROR_VARIABLE errors
    RESULT_VARIABLE result
)

if(NOT AUTOMATION)
    if(NOT result EQUAL 1 OR NOT dumped STREQUAL "" OR NOT errors MATCHES "built without automation")
        message(FATAL_ERROR
            "Without automation the dump must exit 1, say so on stderr and leave stdout empty.\n"
            "exit: ${result}\nstdout: ${dumped}\nstderr: ${errors}")
    endif()
    return()
endif()

if(NOT result EQUAL 0)
    message(FATAL_ERROR "--dump-node-model exited ${result}: ${errors}")
endif()
file(READ "${COMMITTED}" committed)
if(NOT dumped STREQUAL committed)
    message(FATAL_ERROR
        "The runtime's behavior tree nodes no longer match schemas/automation/node-model.xml. "
        "If the change is meant, update the file and the page made from it, from the repository root:\n"
        "  ${RUNTIME} --dump-node-model > schemas/automation/node-model.xml\n"
        "  python3 tools/node-model-docs.py\n"
        "and follow the compatibility rule in docs/contracts/node-model-baseline.md: a removed or renamed "
        "node or port is a breaking change with a changelog entry.")
endif()
