# The station electrical centralization decision model is independent of
# the signalling simulator and its AB/НАБ implementation. It consumes only
# EC snapshots and returns route-readiness decisions.
add_library(openrts_ec STATIC src/interlocking.cpp)
openrts_configure_target(openrts_ec)
