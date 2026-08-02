# EverMem CoreS3 Observer

This branch carries the **EverMem CoreS3 Observer** integration for M5Stack
CoreS3. It is based on ESP-Claw commit
`db4547827f6f136a15e099c1e48d64893fe30c54` and adds the v0.3.0 CoreS3 overlay.

The project short name and intended GitHub repository name are `esp-memory`.

The integration provides:

- conversation memory through `bw_memory_bridge`;
- explicit local Observer sessions through `bw_observer`;
- audio/camera resource arbitration, Flash spool backpressure, and recovery;
- adapter-facing request IDs and idempotent event upload.

The corresponding Docker runtime and validation evidence live alongside this
worktree in the parent project directory and are intentionally not committed
into the ESP-Claw fork. See the parent `README.md` and `WORKSPACE_RUNBOOK.md`.

Do not commit `sdkconfig.defaults.board` after local Device Token injection.
