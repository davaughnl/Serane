# Approval modes

Approval mode determines which actions the engine can take without asking. The CLI defaults to auto. The Node library explicitly starts in ask mode.

## Choose a mode

```bash
pikachu --approvals ask "Review changes and propose a fix"
```

- **ask** permits ordinary reads and read-only commands in the workspace. Edits and other sensitive actions require permission.
- **auto** also permits many local edits, builds, tests, Git operations, and some reads outside the workspace. Project scripts can run arbitrary code.
- **yolo** skips approvals. `-y` is shorthand. Use this only in an isolated environment where unrestricted actions are acceptable.

Set `PIKACHU_APPROVALS` for a CLI default or use `/approvals` during chat.

## Review requests

Check the complete command, paths, or diff. Allow only the operation you intend. A session-wide grant may apply to future calls with similar scope. Applications can [answer permission requests](/docs/permissions) programmatically.

Approvals are not a sandbox. Run untrusted tasks in an isolated environment with restricted credentials, network access, and file permissions.
