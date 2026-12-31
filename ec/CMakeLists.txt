# The station electrical centralization decision model is independent of
# the signalling simulator and its AB/НАБ implementation. It consumes only
# EC snapshots and returns route-readiness decisions.
add_library(openrts_ec STATIC
    src/interlocking.cpp
    src/route_executor.cpp
    src/external_block_adapters.cpp
    src/world_block_permission_provider.cpp)
openrts_configure_target(openrts_ec)
target_link_libraries(openrts_ec PUBLIC openrts_signalling)
