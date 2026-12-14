addtest(pubsub_graphsync_test
    pubsub_graphsync_test.cpp
)

target_include_directories(pubsub_graphsync_test PRIVATE ${AsyncIOManager_INCLUDE_DIR})

target_link_libraries(pubsub_graphsync_test
    genius_node_test
	p2p::p2p_logger
	logger
)

if(MSVC)
    target_link_options(pubsub_graphsync_test PUBLIC /WHOLEARCHIVE:$<TARGET_FILE:genius_node_test>)
elseif(APPLE)
    target_link_options(pubsub_graphsync_test PUBLIC -force_load "$<TARGET_FILE:genius_node_test>")
else()
    target_link_options(pubsub_graphsync_test PUBLIC
        "-Wl,--whole-archive"
        "$<TARGET_FILE:genius_node_test>"
        "-Wl,--no-whole-archive"
    )
endif()

addtest(graphsync_dagsyncer_test
    fake_graphsync.cpp
    graphsync_dagsyncer_test.cpp
)

target_include_directories(graphsync_dagsyncer_test PRIVATE ${AsyncIOManager_INCLUDE_DIR})

target_link_libraries(graphsync_dagsyncer_test
    genius_node_test
	p2p::p2p_logger
	logger
)

if(MSVC)
    target_link_options(graphsync_dagsyncer_test PUBLIC /WHOLEARCHIVE:$<TARGET_FILE:genius_node_test>)
elseif(APPLE)
    target_link_options(graphsync_dagsyncer_test PUBLIC -force_load "$<TARGET_FILE:genius_node_test>")
else()
    target_link_options(graphsync_dagsyncer_test PUBLIC
        "-Wl,--whole-archive"
        "$<TARGET_FILE:genius_node_test>"
        "-Wl,--no-whole-archive"
    )
endif()