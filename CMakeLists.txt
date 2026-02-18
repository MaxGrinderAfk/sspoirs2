cmake_minimum_required(VERSION 3.16)
project(tcp_server VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

find_package(Qt6 COMPONENTS Core Network QUIET)
if (NOT Qt6_FOUND)
    find_package(Qt5 5.15 REQUIRED COMPONENTS Core Network)
endif()

add_executable(tcp_server
    main.cpp
    tcpserver.cpp
    tcpserver.h


    commandprocessor.cpp
    commandprocessor.h
    filetransfer.cpp
    filetransfer.h
    udpserver.h udpserver.cpp
    udpprotocol.h
)

if (Qt6_FOUND)
    target_link_libraries(tcp_server PRIVATE Qt6::Core Qt6::Network)
else()
    target_link_libraries(tcp_server PRIVATE Qt5::Core Qt5::Network)
endif()

if(WIN32)
    target_link_libraries(tcp_server PRIVATE ws2_32)
endif()

install(TARGETS tcp_server
    RUNTIME DESTINATION bin
)
