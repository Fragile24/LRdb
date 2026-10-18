# Configuration, APIs, and process lifecycle

[Back to the implementation plan](../../DISTRIBUTED_KV_PLAN.md).

Status: planned; read the main plan for shared scope and defaults.

## Configuration, RPCs, and client API

### Startup

Preserve no-argument standalone startup at `:8080` with the current `wal.log`. Add `-config <path>` for cluster mode. Use strict JSON decoding and validate before starting goroutines or opening database files.

Example node configuration:

```json
{
  "cluster_id": "lrdb-demo",
  "node_id": "n1",
  "data_dir": "./data/n1",
  "members": [
    {"id": "n1", "client_addr": "127.0.0.1:8081", "peer_addr": "127.0.0.1:9081"},
    {"id": "n2", "client_addr": "127.0.0.1:8082", "peer_addr": "127.0.0.1:9082"},
    {"id": "n3", "client_addr": "127.0.0.1:8083", "peer_addr": "127.0.0.1:9083"}
  ]
}
```

Resolve relative data paths against the configuration file's directory. Require exactly three unique IDs, unique listener addresses, a self member, and a nonempty cluster ID. Supply three example files with distinct node IDs and directories. Peer addresses must be directly reachable; discovery and separate NAT advertisement are deferred.

### Peer endpoints

- `POST /raft/request-vote`: standard Raft vote request and `{term, vote_granted}` response.
- `POST /raft/append-entries`: standard Raft append request and `{term, success}` response. The leader derives matched progress from the acknowledged request.
- Include protocol version, cluster ID, and sender ID in RPC envelopes. Reject incompatible versions, foreign clusters, and unknown sender IDs before changing state. These checks are routing validation, not authentication.
- Disable automatic redirects for peer HTTP clients. Bound bodies, connection waits, and response waits. Validate entry indexes, commands, and sizes before accepting a batch.

### Client endpoints

| Endpoint | Request | Success |
| --- | --- | --- |
| `POST /put` | `{"key":"name","value":"LRdb"}` | `200`, `OK` followed by newline |
| `GET /get?key=name` | Query key | `200`, raw value as `text/plain`; committed missing result is `404` |
| `POST /delete` | `{"key":"name"}` | `200`, `OK` followed by newline, including an absent key |
| `GET /status` | None | JSON status from the addressed node; local observation, not a consensus read |

Reject wrong methods with `405`, invalid input with `400`, and oversized bodies with `413`. Require exactly one JSON object for write endpoints. Keep existing string-valued API behavior; a binary protocol is deferred.

Followers use `307 Temporary Redirect` to the known leader's configured client address, preserving path and query. Unknown leader returns `503`. A timed-out proposed operation returns `504` and explicitly states its outcome may be unknown. A failed node returns `503` while shutting down and logs the storage cause. Do not expose stack traces.

Clients follow only bounded redirects and must be prepared to try another configured node when an address is unreachable. No transparent server-side forwarding or automatic write retry is added.

Status includes node/cluster ID, role, term, leader ID/address when known, last log index, commit index, applied index, and healthy/failed state. It remains available without a majority and must not imply data is current.

### Shutdown

On interrupt or termination: stop accepting new proposals, stop outbound work, fail pending waiters, drain the active apply operation, shut down HTTP servers, close the engine, then close the journal. Do not allow lifecycle waiting to depend on the event loop servicing a blocked network worker. Use bounded network shutdown; rely on journal recovery if the process is forcibly killed.
