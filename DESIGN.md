# Mini-UnionFS Design Document

## 1. Goal and Scope

Mini-UnionFS presents a merged filesystem view from two branches:
- Lower branch: read-only image-like layer
- Upper branch: writable container-like layer

The implementation targets these operations:
- `getattr`, `readdir`, `read`, `write`, `create`, `unlink`, `mkdir`, `rmdir`

Core semantics:
- Upper branch has precedence over lower branch
- First write to lower-only regular file triggers Copy-on-Write (CoW)
- Deleting lower-origin entries creates whiteout markers in upper (`.wh.<name>`)

## 2. Runtime Model

### 2.1 Process Arguments

Program contract:

```text
mini_unionfs <lower_dir> <upper_dir> <mountpoint> [FUSE options]
```

The binary validates:
- `lower_dir` exists, is a directory, and is readable/searchable
- `upper_dir` exists, is a directory, and is readable/writable/searchable

### 2.2 Global State

```c
struct mini_unionfs_state {
    char lower_dir[PATH_MAX];
    char upper_dir[PATH_MAX];
};
```

State is passed as `private_data` to FUSE and accessed in callbacks.

## 3. Path Resolution and Layer Precedence

### 3.1 Resolution Policy

Given virtual path `P`:
1. If matching whiteout exists in upper parent (`.wh.<basename(P)>`) => treat as hidden (`ENOENT`)
2. Else if `upper_dir + P` exists => resolve to upper
3. Else if `lower_dir + P` exists => resolve to lower
4. Else => `ENOENT`

This policy is centralized in `resolve_path()` and reused by `getattr`, `open`, `read`, and `truncate`.

### 3.2 Whiteout Representation

Whiteouts are regular hidden files in upper branch:
- For deleting `/a/b.txt`, create `/upper/a/.wh.b.txt`

Interpretation rule:
- Presence of whiteout hides corresponding lower entry from lookup and readdir output.

## 4. Data Structures

### 4.1 Resolved path result

```c
struct resolved_path {
    char fullpath[PATH_MAX];
    bool in_upper;
};
```

Used to carry physical backing location and layer origin.

### 4.2 Name set for merged directory listings

```c
struct name_set {
    char **items;
    size_t count;
    size_t cap;
};
```

Used by `readdir` to:
- avoid duplicate names
- mark whiteout-target names as hidden

## 5. Operation Design

### 5.1 getattr

- Resolve visible backing path via `resolve_path`
- `lstat` on resolved physical path
- If hidden by whiteout, return `ENOENT`

### 5.2 readdir

Algorithm:
1. Validate directory exists in upper or lower and is not whiteouted
2. Fill `.` and `..`
3. Read upper directory first:
   - If entry matches `.wh.<name>`, add `<name>` to hidden set and do not expose marker
   - Else add normal entry and emit it
4. Read lower directory:
   - Skip names already seen/hidden
   - Emit remaining names

This ensures upper precedence and whiteout filtering.

### 5.3 open/read/write

- `open` resolves path.
- If file is opened with write intent and currently lower-only, trigger CoW before opening.
- `read` uses file handle when available; otherwise resolves and opens transiently.
- `write` writes to upper copy. If needed and no handle path is available, CoW is triggered first.

### 5.4 create

- Ensure parent path exists in upper branch
- Remove whiteout marker for same name if present
- Create file directly in upper

### 5.5 unlink

Cases:
- Upper exists: unlink upper copy
- Lower exists: create whiteout marker so lower is hidden
- Neither exists: `ENOENT`

This matches overlay deletion semantics for a read-only lower layer.

### 5.6 mkdir/rmdir

- `mkdir`: create only in upper, after parent creation and whiteout removal
- `rmdir`:
  - if upper dir exists, remove it
  - if lower dir exists, create whiteout so lower dir is hidden

## 6. Copy-on-Write Details

`copy_up_file(path)`:
1. If upper file already exists, return success
2. Validate lower source exists and is regular file
3. Ensure upper parent directories exist
4. Remove whiteout if present for same name
5. Copy bytes lower -> upper
6. Preserve basic mode bits (`st_mode & 0777`)

Lower content remains unchanged by design.

## 7. Error Handling Policy

- Negative errno style for FUSE callbacks
- Typical mappings:
  - `-ENOENT`: missing or whiteouted
  - `-EISDIR`: file-only operation attempted on directory
  - `-EEXIST`: create/mkdir on existing visible path
  - `-ENOTDIR`: directory operation attempted on non-directory path
  - `-ENOTEMPTY`: `rmdir` target not empty in merged view
  - `-EBUSY`: root directory (`/`) removal attempt

## 8. Edge Cases and Behavior Notes

- Whiteout entries are not visible in mounted view.
- If a name exists in both layers, upper entry wins.
- Deleting an upper file that also exists in lower creates whiteout to keep it hidden.
- CoW currently applies to regular files only.

## 9. Testing Strategy

### 9.1 Automated

Use provided `test_unionfs.sh` to verify:
- merged visibility from lower
- CoW write behavior
- whiteout creation and hiding

### 9.2 Manual checks

- Duplicate filenames across layers
- Nested directory behavior (`readdir`, `mkdir`, `rmdir`)
- Re-mount persistence of whiteout masking

## 10. Known Limitations

- This baseline implementation focuses on required operations only.
- Advanced metadata propagation (uid/gid/timestamps/xattrs) is not fully implemented.
- Symlink/rename/hardlink paths are outside current assignment scope.

## 11. Manual Test Matrix (Edge Cases)

| ID | Scenario | Setup | Action | Expected Result |
|---|---|---|---|---|
| M1 | Upper precedence | `lower/a.txt=LOW`, `upper/a.txt=UP` | `cat mnt/a.txt` | Output is `UP` |
| M2 | CoW first write | `lower/base.txt` only | `echo x >> mnt/base.txt` | `upper/base.txt` created and modified, `lower/base.txt` unchanged |
| M3 | Repeated write after CoW | after M2 | `echo y >> mnt/base.txt` | only upper copy changes, no re-copy behavior issues |
| M4 | Whiteout for lower-only file | `lower/del.txt` only | `rm mnt/del.txt` | `upper/.wh.del.txt` exists, file hidden in mount, still in lower |
| M5 | Delete upper+lower same name | `lower/k.txt`, `upper/k.txt` | `rm mnt/k.txt` | upper file removed and whiteout created to hide lower |
| M6 | `readdir` whiteout filtering | after M4 | `ls -a mnt` | `del.txt` not shown, `.wh.del.txt` not shown |
| M7 | `rmdir` non-empty merged dir | `lower/d/x` | `rmdir mnt/d` | fails with `ENOTEMPTY` |
| M8 | `rmdir` empty lower dir | `lower/emptydir` with no visible entries | `rmdir mnt/emptydir` | succeeds by creating whiteout marker |
| M9 | Already whiteouted path | path hidden by `.wh.*` | `rm mnt/name` or `rmdir mnt/name` | returns `ENOENT` |
| M10 | Remount persistence | perform M4 then unmount/remount | `ls/cat mnt` | whiteout masking remains effective |
