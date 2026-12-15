# Agent-independent storage, desktop services and CLI transport.
set(WORKBENCH_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/src/KimiServer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/AppSession.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/BrainService.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/ErrorKind.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/InterprocessLock.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/LogLevel.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/SecondBrain.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/SettingsStore.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/ThinkingLevel.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/Vault.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/WebSearchProvider.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/WebSearchService.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/default_paths.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/paths.cpp
    ${CMAKE_CURRENT_LIST_DIR}/src/project_paths.cpp
)
