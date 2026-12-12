# DAG Acceptance Window, Controls and Behind Check

A node accepts a transaction only when its section is at most `DAG_SECTION_WINDOW`
(15) sections from its current section (`Dag::prove_transaction`).

## Cache lag

The cache (`DagCache::check_and_update_cache`) applies a section to the balances and
writes its control hash. Both are final. The cache lag `CACHE_LAG_SECTIONS` is one
section more than the window. When the cache reaches section X, the current section is
at least X + 16, so a late transaction for X is refused as `TooSectionDiff`.

With a lag of 15, a transaction for X was still accepted after the cache. It was not in
the cached balances, and `Dag::save_transaction` removed the control of X.

## Missing controls

`Dag::network_request_control_section` cuts the requested range at its own cache section
and answers only with all controls of that range; else it sends no answer, and the
control search of the peer times out and asks again. When a control is missing, it
generates the chain again from the control before it, up to the cache section, and only
when this is at most `CONTROL_REGEN_MAX_SECTIONS`. It does not clear the controls above
the missing one.

`Dag::find_last_control` with `disable_break` reads only the sections that can hold a
control (each 20th section) and has no distance limit. `start_control` uses it, so a node
starts a generation from section 0 only when it has no control above section 0.

## Behind check

`Dag::start_check` returns at once for a Ready server node. A full node that falls more
than the window behind stays Ready and refuses all live traffic. A transaction more than
the window ahead calls `Dag::start_behind_check`, at most once in
`BEHIND_CHECK_INTERVAL_MS`. It sends `DagSyncLastInfo` to the neighbours and keeps the
Ready status. Only full nodes answer it, and only answers with luminance 2 or more count.
`Dag::network_status_sync_response` starts a sync only for an answer with a section more
than the window ahead. Other answers change nothing: a peer one section ahead or with a
newer control is normal skew, so the answers do not go to `Dag::handle_sync_request`. The
check ends after `BEHIND_CHECK_INTERVAL_MS` or when a sync starts. An unverified
transaction can thus cause one `DagSyncLastInfo` request per interval, and nothing more.
Without a full neighbour, nothing changes.

## Incident of 2026-12-08

On the release node 1 the cache wrote the control of section 15315340 when the current
section was 15315355. Ten seconds later a late transaction changed that section and
removed its control. A peer then requested the controls of that range. The node cleared
the controls of about 1,100 sections and generated the chain from section 0 on the event
loop for 59 minutes. It then was Ready and 506 sections behind, did not sync, and wrote
its own sections from the transactions of the clients that follow it. The network split
in two.
