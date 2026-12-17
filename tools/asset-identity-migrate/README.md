# Cerberus-AssetIdentityMigrate

Offline reconciliation of duplicate asset handles. No engine dependencies.

```powershell
# Dry run (default): reports duplicate groups, files to rewrite, conflicts, orphans. Writes nothing.
Cerberus-AssetIdentityMigrate --project-root E:\Dev\Cerberus-Engine\Cerberus-Editor --report

# Apply: only after reviewing the report.
Cerberus-AssetIdentityMigrate --project-root E:\Dev\Cerberus-Engine\Cerberus-Editor --apply
```

| Option | Effect |
|---|---|
| `--report` | Dry run (default) |
| `--apply` | Back up, rewrite references, remove retired registry rows, re-validate |
| `--backup-dir <dir>` | Default `<root>/Backups/asset-identity-<timestamp>/` |
| `--resolve-ties-lowest-handle` | Resolve reference-count ties by lowest handle; otherwise ties are CONFLICTs and left untouched |

Survivor = handle with the most references. Aborts before any write if the backup fails. Rewrites are
atomic (temp + rename). Exit codes: 0 ok, 1 usage, 2 I/O, 3 conflicts remain, 4 backup failed, 5 validation failed, 6 other.
Handles referenced but absent from the registry (orphans) are reported, not fixed.
