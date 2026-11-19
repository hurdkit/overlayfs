#!/usr/bin/env python3
"""Prove that tests/crash can fail: break the planner or the executor in
one place at a time and require the crash matrix to notice.

Usage: tests/mutants.py [CC]   (run from the repository root)

Each mutant is a text replacement in a copy of the sources.  A mutant
the matrix does not catch is printed as SURVIVED and the exit status is 1.
"""
import os, shutil, subprocess, sys, tempfile

MUTANTS = [
    ("copy-up links the copy before it is synced", "txn_plan.c",
     "      add_obj (p, ST_SET_ATTRS, R_TMP0, SV_OLD);\n"
     "      add_obj (p, ST_SYNC, R_TMP0, SV_OLD);\n      if (detached)",
     "      add_obj (p, ST_SET_ATTRS, R_TMP0, SV_OLD);\n      if (detached)"),
    ("directory copy-up is not synced before it gets its name", "txn_plan.c",
     "      add_obj (p, ST_SYNC, R_TMP0, SV_OLD);\n"
     "      add_rename (p, R_STAGING, N_TMP0, R_SRC_DIR, N_SRC, true, SV_NEW);\n"
     "      add_commit (p);\n"
     "      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);\n"
     "      add_obj (p, ST_SET_TIMES",
     "      add_rename (p, R_STAGING, N_TMP0, R_SRC_DIR, N_SRC, true, SV_NEW);\n"
     "      add_commit (p);\n"
     "      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);\n"
     "      add_obj (p, ST_SET_TIMES"),
    ("directory copy-up leaves the staging directory unsynced after the "
     "rename", "txn_plan.c",
     "      add_commit (p);\n"
     "      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);\n"
     "      add_obj (p, ST_SET_TIMES",
     "      add_commit (p);\n      add_obj (p, ST_SET_TIMES"),
    ("mkdir leaves the staging directory unsynced after the rename",
     "txn_plan.c",
     "      add_commit (p);\n"
     "      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);\n"
     "      return 0;",
     "      add_commit (p);\n      return 0;"),
    ("rmdir of an upper-only directory empties it in the staging directory "
     "before the move is synced", "txn_plan.c",
     "      add_commit (p);\n"
     "      add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);\n"
     "      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);\n"
     "      add_dir_name (p, ST_PURGE_WORK, R_STAGING, N_TMP1, SV_NEW);\n"
     "    }\n  else\n    {",
     "      add_commit (p);\n"
     "      add_dir_name (p, ST_PURGE_WORK, R_STAGING, N_TMP1, SV_NEW);\n"
     "    }\n  else\n    {"),
    ("recovery empties a staged directory that upper still names",
     "txn_exec.c",
     "  if (!g->exists || g->kind != PR_DIR)\n    return 0;",
     "  return 0;"),
    ("recovery removes a staged directory whose \"..\" is elsewhere",
     "txn_exec.c",
     "  for (size_t at = 0; !err && !stuck && at < names.len;\n"
     "       at += strlen (names.buf + at) + 1)\n"
     "    err = staged_astray (env, names.buf + at, &stuck, log);\n", ""),
    ("directory rename records the target for recovery though the plan "
     "leaves it alone", "txn_plan.c",
     "    | ((unlink_dst || move_dst_out) && dst->lower_positive ? GUARD_DST : 0);",
     "    | (dst->lower_positive ? GUARD_DST : 0);"),
    ("file rename does not sync the new name before the whiteout", "txn_plan.c",
     "  add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);\n", ""),
    ("file rename puts the whiteout first", "txn_plan.c",
     "  add_link (p, R_DST_DIR, N_DST, R_SRC_OBJ,\n"
     "\t    dst_empty_slot ? LINK_EXCL : LINK_REPLACE, SV_WINDOW);\n"
     "  if (!dst_empty_slot)\n    p->irreversible = p->nsteps - 1;\n"
     "  add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_WINDOW);\n"
     "  add_link (p, R_SRC_DIR, N_SRC, R_WHITEOUT, LINK_REPLACE, SV_NEW);\n"
     "  add_commit (p);",
     "  add_link (p, R_SRC_DIR, N_SRC, R_WHITEOUT, LINK_REPLACE, SV_NEW);\n"
     "  add_link (p, R_DST_DIR, N_DST, R_SRC_OBJ,\n"
     "\t    dst_empty_slot ? LINK_EXCL : LINK_REPLACE, SV_WINDOW);\n"
     "  add_commit (p);"),
    ("file rename has no guard, so a crash can leave both names", "txn_plan.c",
     "  add_guard (p, GUARD_RENAME);\n  add_link (p, R_DST_DIR",
     "  add_link (p, R_DST_DIR"),
    ("file rename clears the guard before the whiteout is synced", "txn_plan.c",
     "  add_commit (p);\n  add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);\n"
     "  add (p, ST_GUARD_CLEAR, SV_NEW);\n  return 0;\n}\n\nstatic error_t\nplan_rename_dir",
     "  add_commit (p);\n"
     "  add (p, ST_GUARD_CLEAR, SV_NEW);\n  return 0;\n}\n\nstatic error_t\nplan_rename_dir"),
    ("a failed step after a replacing link is not tried again", "txn_exec.c",
     "      if (err && i <= p->commit && p->irreversible < i)",
     "      if (0)"),
    ("recovery does not finish the rename of a file", "txn_exec.c",
     "      if (g[0].kind == PR_NONDIR && g[1].kind == PR_NONDIR\n",
     "      if (0 && g[0].kind == PR_NONDIR && g[1].kind == PR_NONDIR\n"),
    ("recovery does not finish the rename of a directory", "txn_exec.c",
     "      else if (g[0].kind == PR_DIR && g[1].kind == PR_ABSENT\n",
     "      else if (0 && g[0].kind == PR_DIR && g[1].kind == PR_ABSENT\n"),
    ("the undo leaves a link it made into a free slot", "txn_exec.c",
     "      else if (s->op == ST_LINK)\n\terr = layer_unlink (m, ref_obj (env, a, s->dir),\n\t\t\t    ref_name (a, s->name));\n",
     ""),
    ("file rename over a lower name uses one rename", "txn_plan.c",
     "  if (!src->lower_positive)\n    {\n      add_rename (p, R_SRC_DIR",
     "  if (true)\n    {\n      add_rename (p, R_SRC_DIR"),
    ("rmdir of a merged directory has no guard", "txn_plan.c",
     "      add_guard (p, GUARD_SRC);\n      add_rename (p, R_SRC_DIR, N_SRC, R_STAGING, N_TMP1, true, SV_WINDOW);",
     "      add_rename (p, R_SRC_DIR, N_SRC, R_STAGING, N_TMP1, true, SV_WINDOW);"),
    ("rmdir clears the guard before the staging directory is synced", "txn_plan.c",
     "      add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);\n"
     "      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);\n"
     "      add (p, ST_GUARD_CLEAR, SV_NEW);\n"
     "      add_dir_name (p, ST_PURGE_WORK",
     "      add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);\n"
     "      add (p, ST_GUARD_CLEAR, SV_NEW);\n"
     "      add_dir_name (p, ST_PURGE_WORK"),
    ("rmdir of a merged directory plans no step", "txn_plan.c",
     "      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);\n"
     "      add_dir_name (p, ST_PURGE_WORK, R_STAGING, N_TMP1, SV_NEW);\n"
     "    }\n  else\n    {",
     "      add_dir_name (p, ST_SYNC, R_STAGING, N_NONE, SV_NEW);\n"
     "      add_dir_name (p, ST_PURGE_WORK, R_STAGING, N_TMP1, SV_NEW);\n"
     "    }\n  else if (0)\n    {"),
    ("mkdir over a whiteout has no guard", "txn_plan.c",
     "  add_guard (p, GUARD_SRC);\n  add_dir_name (p, ST_UNLINK, R_SRC_DIR, N_SRC, SV_WINDOW);",
     "  add_dir_name (p, ST_UNLINK, R_SRC_DIR, N_SRC, SV_WINDOW);"),
    ("mkdir over a whiteout is not opaque", "txn_plan.c",
     "  add_obj (p, ST_SET_OPAQUE, R_TMP0, SV_OLD);\n  add_obj (p, ST_SYNC, R_TMP0, SV_OLD);\n  add_guard",
     "  add_obj (p, ST_SYNC, R_TMP0, SV_OLD);\n  add_guard"),
    ("mkdir over a whiteout does not sync the marker", "txn_plan.c",
     "  add_obj (p, ST_SET_OPAQUE, R_TMP0, SV_OLD);\n  add_obj (p, ST_SYNC, R_TMP0, SV_OLD);\n  add_guard",
     "  add_obj (p, ST_SET_OPAQUE, R_TMP0, SV_OLD);\n  add_guard"),
    ("unlink over a lower name removes the upper file and leaves no whiteout", "txn_plan.c",
     "  if (s->upper == US_NONDIR && !s->lower_positive)\n    add_dir_name (p, ST_UNLINK",
     "  if (s->upper == US_NONDIR)\n    add_dir_name (p, ST_UNLINK"),
    ("directory rename leaves no whiteout at a source that exists below", "txn_plan.c",
     "  bool src_needs_whiteout = src->lower_positive;",
     "  bool src_needs_whiteout = false;"),
    ("directory rename over a lower name is not made opaque", "txn_plan.c",
     "  if ((dst->lower_positive || dst->parent_merged)\n      && src->upper != US_DIR_OPAQUE)",
     "  if (false)"),
    ("directory rename clears the guard without syncing the source directory", "txn_plan.c",
     "      add_dir_name (p, ST_SYNC, R_SRC_DIR, N_NONE, SV_NEW);\n"
     "      add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_NEW);",
     "      add_dir_name (p, ST_SYNC, R_DST_DIR, N_NONE, SV_NEW);"),
    ("recovery never links a whiteout", "txn_plan.c",
     "  return dir_exists && slot == US_ABSENT ? GA_LINK_WHITEOUT : GA_NOTHING;",
     "  (void) dir_exists, (void) slot;\n  return GA_NOTHING;"),
    ("recovery removes the guard before the whiteout is synced", "txn_exec.c",
     "\terr = link_whiteout (m, env, &g[i].dir, slots[i].name, LINK_EXCL);\n"
     "\tif (!err)\n\t  err = layer_sync (&g[i].dir.o, true);\n",
     "\terr = link_whiteout (m, env, &g[i].dir, slots[i].name, LINK_EXCL);\n"),
    ("the executor does not undo a failed window", "txn_exec.c",
     "  if (undo (m, env, p, first, i, a))\n    env->failed = true;",
     "  if (0)\n    env->failed = true;"),
    ("the guard is published without syncing the work directory", "txn_exec.c",
     "  if (!err)\n    err = layer_sync (&env->work.o, true);\n  if (file.o.handle)",
     "  if (file.o.handle)"),
    ("the guard is unlinked without syncing the work directory",
     "txn_exec.c",
     "  if (!err)\n    err = layer_sync (&env->work.o, true);\n  return err;\n}",
     "  return err;\n}"),
    ("a step that fails after the commit leaves the guard and lets "
     "writes go on", "txn_exec.c",
     "      if (a->guard_set)\n\tenv->failed = true;\n      return err;",
     "      return err;"),
    ("a guard that could not be removed counts as removed", "txn_exec.c",
     "\tif (!err)\n\t  a->guard_set = false;\n\treturn err;",
     "\ta->guard_set = false;\n\treturn err;"),
    ("the shared whiteout is not synced at mount", "txn_exec.c",
     "  if (!err)\n    err = layer_sync (&env->whiteout.o, true);\n", ""),
    ("the staging wipe deletes files it did not make", "txn_exec.c",
     "      layer_put (&p.obj);\n      if (log)\n\tlog (\"left in the work directory, not made by the overlay\", name);\n      return 0;",
     "      layer_put (&p.obj);\n      return layer_unlink (m, &env->staging, name);"),
    ("slot_probe ignores an opaque upper directory", "txn_exec.c",
     "    case PR_DIR_OPAQUE:\n      s->visible = V_DIR;\n      break;\n    case PR_DIR:",
     "    case PR_DIR_OPAQUE:\n    case PR_DIR:"),
]

def main():
    cc = sys.argv[1] if len(sys.argv) > 1 else "cc"
    root = os.getcwd()
    files = ["txn_plan.c", "txn_exec.c", "merge.c", "txn.h", "overlayfs.h",
             "layer.h", "merge.h", "tests/crash.c", "tests/layer_model.c",
             "tests/layer_model.h"]
    survived = 0
    for title, name, old, new in MUTANTS:
        with tempfile.TemporaryDirectory() as tmp:
            os.mkdir(os.path.join(tmp, "tests"))
            for f in files:
                shutil.copy(os.path.join(root, f), os.path.join(tmp, f))
            path = os.path.join(tmp, name)
            text = open(path).read()
            if text.count(old) != 1:
                print(f"STALE     {title}: the text to replace occurs "
                      f"{text.count(old)} times in {name}")
                survived += 1
                continue
            open(path, "w").write(text.replace(old, new))
            build = subprocess.run(
                [cc, "-std=gnu11", "-O2", "-D_GNU_SOURCE", "-w", "-I.",
                 "tests/crash.c", "tests/layer_model.c", "txn_plan.c",
                 "txn_exec.c", "merge.c", "-o", "crash"],
                cwd=tmp, capture_output=True, text=True)
            if build.returncode != 0:
                print(f"NO BUILD  {title}\n{build.stderr}")
                survived += 1
                continue
            try:
                run = subprocess.run(["./crash"], cwd=tmp, capture_output=True,
                                     text=True, timeout=600)
                code, err = run.returncode, run.stderr
            except subprocess.TimeoutExpired:
                code, err = -1, "FAIL timeout\n"
            if code == 0:
                print(f"SURVIVED  {title}")
                survived += 1
            else:
                first = next((l for l in err.splitlines() if l.startswith("FAIL")),
                             f"exit {code}")
                print(f"killed    {title}\n            {first[:150]}")
    print(f"{len(MUTANTS) - survived} of {len(MUTANTS)} mutants killed")
    return 1 if survived else 0

if __name__ == "__main__":
    sys.exit(main())
