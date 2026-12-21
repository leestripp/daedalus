# Agent State Machine

The public [AgentState enum](../include/daedalus/types/AgentState.h)
defines the states and their meanings. Hosts receive transitions through
`AgentSink::on_state_change`. State changes can reflect work such as
planning, tool approval or compression. A turn can end in `Done`,
`Cancelled` or `Error`.

The optional verification loop is disabled by default. Hosts that enable
it set `AgentConfig::verification_enabled`. See the
[embedding guide](embedding.md) for lifecycle and callback details.
