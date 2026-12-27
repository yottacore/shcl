# Changelog

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## Unreleased

### Upgrading

- C's setters return a `shcl_set_status`, and `SHCL_SET_OK` is 0. They returned 1 for a write that applied in 2.x, so 2.x code that tests a setter with `!= 0` reads every write that applied as a failure. Compare the result with `SHCL_SET_OK`.

- A string read of an array value gives its text in brackets, such as `[a, b, c]`. An index such as `r(0)` picks an instance of `r`, never an array item, so an array read or `shcl get --array` gives the items.

### Changed

- Only a stamp shcl has written decides a file's format: `## SHCL format 3.0`, the info block's `##    Format   3.0`, and beta1's `##    Format   3`, or one naming a newer format. Any other stamp line, such as `## SHCL format 2.0`, `##    Format   2` or a dev pin's `3.0-a37`, is ignored and stays in the file as typed, so the mtime and the content decide the format, a save adds this format's stamp at the end, and `migrate` no longer rewrites an older Format line in place. `H007` is retired, since no stamp that counts names an older format.

- `migrate()`, `migrate_unstamped()`, `upgrade()` and `upgrade_file()` count a comma list in `ambiguous` when its comma sits inside a backtick, paren, bracket or brace pair, such as `` sql: `select a, b from t` `` or `k: sma(close, 10)`, even with `from`. They used to split it into an array as 2.x read it, at exit 0. With `from`, `migrate()` rewrites nothing in the file then, a load that converts keeps that line as typed, and `shcl migrate` and `shcl upgrade` exit 7 and say what the count is. Without `--from`, they count those values on a line of their own, apart from the ones `--from` rewrites, and say to quote each one or split it by hand, then run again.

- An int read of a number with a leading zero, such as `mode: 0644` or `zip: 02134`, is `BadType` at Standard and Strict, where it read as decimal. Write `0o644` for octal or `644` for decimal. `shcl get --int` names both in its message. Loose still reads it as decimal, and a float read is unchanged. The `int` and `int-array` ops of `shcl set` refuse one as a bad int, where they wrote it as decimal.

- `shcl get` prints no type's zero under the default `--on-bad=flag`. A read that isn't Good prints nothing, an empty value prints an empty line at exit 2, and under `--slots` a slot that isn't Good has an empty value. An array read with no elements prints no line. `--default=` reads an empty or missing value as an empty line at exit 0.

- Validation reports `V008` for a field written more than once under one parent with no children, when the schema gives it no `repeat`, such as `name: a` then `name: b`, or 2 plain blocks that merged. Such a file used to pass `check --schema` and Strict, and then read as `Multiple`. Instances with children are unchanged.

- `load_file_opts()` with `migrate`, `upgrade()` and `upgrade_file()` convert a file found to be from 1.0, 1.1 or 2.0 by that format's own reading of a quoted name, where they used to keep a name with a backslash pair as typed and count it lost. 1.x read `"a\"b"` as typed, so it becomes `'a\"b'`, a field apart from `'a"b'`. 2.0 resolved it, so it becomes `'a"b'`, which `from_v2` also gives. A selector 1.x matched otherwise stays as typed and counts as lost: a quoted one holding a comma and a space, which matched an array too, and from 1.0 one with a backslash pair, which it matched as typed. `migrate()` doesn't find the format, so it still keeps such a name as typed.

- `load_file_opts()` with `migrate`, `upgrade()` and `upgrade_file()` convert a file found to be from a dev build pinned between 3.0-1f8 and 3.0-a37 by that build's own rules, rather than 2.x's. A backslash outside double quotes was text there and stays text, so `C:\temp` keeps its backslash, and `"x\ty"` gets `◉TAB◉`. A line that build refused stays as typed.

- `upgrade()` and `upgrade_file()` work out a file's format with `find_format()`, and `upgrade_file()` and `shcl upgrade` pass it the file's mtime. A file found to be 3.0-9ef or later is left as it is, its errors kept as typed, as a load with `migrate` keeps them. A file with no stamp and a broken line used to go through the 2.x migration whatever its date. `upgrade_dated()` is `upgrade()` with an mtime (each binding's spelling).

- `upgrade()` and `upgrade_file()` work out the format of a file stamped beta1's `##    Format   3`, or a dev pin such as `3.0-a37`, as the load does, and convert it by that format's steps. They used to leave such a file alone, where a load with `migrate` converted it. A file stamped `3.0` is still left alone.

- `upgrade()`, `upgrade_dated()`, `upgrade_file()` and `LoadOptions` take `from` in place of `from_v2` (each binding's spelling), naming the format the file was written in, such as `2.0`, `3.0-a37` or a major alone, `1`. It overrides the file's stamp and what `find_format()` reads off it. `from_v2` was `from` `2.0`. `known_format()` says whether `from` takes a name. Any other name, such as `1.2`, `2.0.0`, a newer format's or a pin no format has, converts nothing. `upgrade()` and `migrate()` give the input back with `bad_from` set, `upgrade_file()` gives a `BadFrom` error and writes nothing, and a load with `migrate` reads the file as it is, with an `E030` error at line 0, so a Strict load fails.

- `migrate()` and `migrate_unstamped()` take `from` in place of `from_v2` too, and convert by the named format's step, so `from` `2.0` gives a quoted name with a backslash pair its 2.0 reading, where `from_v2` kept it as typed and counted it lost.

- `shcl migrate` and `shcl upgrade` take `--from=FORMAT` in place of `--from-2x`, and pass it to the library's `from`. `--from-2x` was `--from=2.0`. A name no format has is a usage error, exit 1, by the library's `known_format()`. The `H007` hint names `--from=FORMAT` too. `--from-2x` is refused with a pointer to `--from=2.0`, since beta1's hint and docs still name it.

- `upgrade()` and `upgrade_file()` take a `banner` argument after `from` (each binding's spelling). With it they write the info block as before. Without it, an old block comes off and the fresh text ends with the stamp a save writes. `shcl upgrade` still writes the block.

- `to_text_keep_lines()` refuses a document from a newer format, as its save does, so a program that saves through that text can't write a newer format's file back by this reader's rules. Its return type changes in every binding: Rust gives `Result<(String, bool), SaveError>`, Go adds an `error`, Python raises `SaveTooNew`, C returns `shcl_save_result` with the text in an out-parameter, and C++ gives a `SaveResult` first in a tuple.

- Every save names the format it was written by. A file with a Format line or stamp gets it rewritten where it is to name `3.0`, and a file without one gets `## SHCL format 3.0` as its last line. `fmt`, `set`'s print and `fmt --check` see the same text, so a canonical file without the stamp is one `fmt --check` reports. A file naming a newer format keeps its line. A save that keeps lines adds only that line to an unedited file. A merge writes one Format line where a layer's and the base's differ only in the format they name.

- `children` and `instances` exit 3 on a path that matches nothing, as `get` does, with `cannot list PATH: no field at that path (in FILE)` on stderr. They used to exit 0 with no output, the same as for an empty section. A node with no children still lists nothing at exit 0, and `count` still prints 0 at exit 0.

- An installer run that would put an older release over a newer install says so in its plan and its receipt, and on the stable channel says how to keep the newer one. It also removes the drop-ins, man page, and completions that the older release doesn't include, so they don't sit beside a binary they don't match.

- A save checks the bytes at the path it writes, every time, whatever file the path names now. It writes when they're what the load read or what this document's last save wrote, or when nothing is there, as an editor does. So a file deleted since the load is written back, where beta1 refused it as changed, and a save-as to a new name is still written. Unless `force` is set, a save onto a file the document never read is refused as changed, where it used to write. A save-as is one case, and a document from `parse` over an existing file is another. A save to the same relative name from another working folder is refused the same way.

- `set --write` and `fmt --write` write back a FILE deleted while they ran, and say `FILE: created`, as the library's save does. They used to refuse it as changed since it was read.

- A comment run that a blank line sets off from the field below it belongs to the line above it, or to the file at the top, in every binding. So a remove, `clear_comments`, or `comments` on that field leaves it alone, where before they took it as the field's own comment, and a remove of the first field no longer takes the file's header comment or its info block. A comment added to the field goes right above it, under the blank. A remove still takes the comments right above the field and right under it, up to a blank line.

- A remove keeps the blank line above the field it takes, above the next field, so a gap between 2 groups stays as it does when the line is cut in an editor. Removing one field of a dotted pair keeps the blank line above the pair the same way. It used to take the blank line with the field.

- A set that folds 2 instances of one name and value, such as `--set=b(y)=x` with a `b: x` above, keeps the blank line above the instance that folds above the next line, as a remove does. It used to drop it, or leave it between the 2 instances' comments.

- A load that folds 2 instances of one name and value, such as `b: x` written twice, keeps the blank line above the second one above the next line, as a set that folds them does. It used to stay with the first instance, between the 2 instances' comments, or above the first instance's line, and the next line lost its blank. A kept line the fold hands to the end of the file stays after the comments read before it.

- `instances`, `get --array`, and `get --slots` print a value quoted when it has any line break that Python's `splitlines()` splits at. Besides LF and CR, those are VT, FF, U+001C to U+001E, U+0085, U+2028, and U+2029. Those used to print bare, so a consumer splitting the output counted more values than there were.

- A file whose stamp names a newer minor of this format, such as `## SHCL format 3.1`, is a newer format: the load hints `H006`, no save writes it, and `upgrade` leaves it alone, as for a newer major. `H006` and `H007` name this reader's format as `3.0`.

- The info block's version row is `##    Format   3.0`, in `init`, a creating `set --write`, `banner on`, `upgrade`, and `GEN_BANNER` (each binding's spelling), and `migrate` stamps `##    Format   3.0` too. beta1's `##    Format   3` still reads as format 3.0. So `banner on` replaces a beta1 block at the end of a file rather than leaving it as it is, unless its Format line is the one a save rewrites to `3.0`. Then the block already reads as the one a save writes, so it stays, the author's lines in it too. `banner on` and `banner off` take a `## SHCL format` stamp off where they take a Format line off, and a block kept at the top gets its stamp set to this format. They also take off an old block under a field, among lines indented below it that no field takes, which they used to leave with its old Format line.

- A FreeBSD system install goes in `/usr/local/shcl`, where FreeBSD keeps what isn't part of the base system. It went in `/opt/shcl`. install.bash moves an install from there and removes the old one, so there aren't 2, and `--uninstall --target=system` removes either.

### New

- `set_stacked(path, on)` (each binding's spelling) writes the list at a path one `- ` item per line, or in brackets again with on false. Later array setters on the field keep the form. Before, only a list the file already had stacked was written that way.

- Hint `H010`: a file line whose bare number in a selector picks an instance by position, such as `node(2)`, where another instance of that name has that number as its value, gets a hint naming the quoted spelling, `("2")`, that picks it by value. The line binds as before.

- A schema `field` takes a `meta` key for a program's own data, with any value and any lines under it. Validation and `init` read none of it. Any other unknown key is still `V090`, and its message now says a program's own keys go under `meta`.

- A save can add the info block: the `banner` save option (each binding's spelling) gives the document the block `set_banner(true)` adds, then saves, so the file ends with it and its Format line is the stamp. Without it, a save adds only the stamp.

- `find_format()` (each binding's spelling) gives the format a text was written in, from its stamp and the file's mtime. A stamp that names a whole format settles it. beta1's `Format 3` leaves every 3.0 format, and the mtime takes off those published after it. Of the formats those leave, the one whose rules refuse the fewest of the text's lines with a tell wins, and a tie goes to the newest. A tell is a spelling such as `a: 1, 2`, `a: x"y`, `a: "x" "y"`, `a: "t\"wo"`, `-` items or `[1, 2]`, or the info block an older `init` wrote.

- `load_file_opts()` with `migrate` loads a file that may be older than this format by converting it in memory, from the format `find_format()` gives its text and its mtime. A save of that document over the file gets every check a save does, a newer format's refusal included.

- Hint `H009`: 2 plain blocks that merge into one, such as `planet:` twice, each with a `name:` under it, get a hint on the later block's line. It names the earlier line and the children that repeat, and says to give each block a value, as in `planet: Earth`. `H001` still reports, since arrays may be what was meant.

### Fixed

- A comment by a repeated line could end up as another field's, so a remove of that field dropped it at exit 0. With a blank line above the first `srv:`, a comment right above a second `srv:` went to the field above both. A comment under a repeated line, with a blank under it, went to the next field. The comment now stays with the field it was written for. A set that makes 2 lines equal, a merge, and `upgrade` did the same, and they're fixed too, in every binding.

- A comment alone in a section that's written twice, such as a commented-out option under a second `srv:`, went with the last field of the first one. So a remove of that field dropped it at exit 0. It stays in the section now, with a blank line above it. The same goes when the section with only comments is the first one, or is in a layer, or when a set makes 2 sections equal. A layer still drops the comments of a base section when neither one has a field in that section. `fmt` puts that blank line above a comment that opens the second `srv:` with a field under it too, so a set there still keeps the file's lines.

- A comment at the end of a section, with a blank line under it, went with the first field added when the section was opened again, so a remove of that field dropped it. It stays with the field above it now, in every binding. That's also so after a merge, or a set that makes 2 sections equal.

- A new field set in a section that ends in a comment, such as a commented-out option with a blank line under it, was written right under that comment. So a remove of the field dropped the comment at exit 0. A blank line goes between them now, in every binding, and also in a section with only comments. With no blank line above or under the comment, it still goes with the new field.

- A comment that ends a section, with a blank line and then a dotted line such as `db.name: x` under it, also went with a new field set in that section. The blank line was on `name` rather than on `db`, so the set didn't see it. The comment stays with the section now, in every binding, and also after `fmt` or a save writes the dotted line as a block.

- A layer that replaced a field moved a comment set off below that field to right above the new one, where it read as the new field's own. It stays below the field now, with its blank lines. The comment at the top of a file or section keeps the blank line under it when a layer replaces the first field.

- `fmt` wrote a comment between a header and its raw block, such as one between `motd:` and its `~~~`, above the blank line over the header, so it read as a comment on the field above. It goes right above the header now, under that blank line, in every binding.

- A comment with a blank line under it, above a dotted line such as `a.b: 1`, was written inside `a`, so a remove of `a` dropped it. It stays above `a:` now, with the field before it, in every binding. Between 2 lines of the same block, such as `a.b: 1` and `a.c: 2`, it's still inside `a`. The comment at the top of a file whose first line is dotted stays at the top.

- An index on a file line could count 2 equal raw blocks or lists as 2, even though the load joins them into one. Its field then went to another instance at exit 0, and `fmt --write` kept it there. It only happened when the fence or the `- ` items were on the lines under the field. The same blocks written as `q: ~~~`, and lists in brackets, were read right. The 2 are now one from the line that makes them equal, so later fields under them keep file order too. This is fixed in every binding.

- An index on a line under an `E028` array gave `E003` when the field it counts was under an earlier line of that name without a value. An example is `b(0).c` under `a: []`, when an `a:` with `b: 1` under it comes first. The index finds the field now.

- `fmt --write` dropped a comment on or above an index line that picks an array line, as `route(0):  # the api` does after `route: [GET, POST]`, when the index line had fields under it. The array line is `E028` there, and only its own comment goes with it now. A comment on the second of 3 equal array lines was dropped the same way.

- `upgrade` and `migrate` could move a field to another instance in a file written for 1.1 to 3.0-a37. It took 2 equal raw blocks or lists of one name and an index line after them, since those formats counted the 2 as separate until the end of the file. Such a line is named now, and nothing is written.

- A `V001` message for an unknown field had the field's whole path, so each unknown field under a very long name repeated the name, and a crafted 1 MB file checked against a schema could take gigabytes. A path past 200 characters is cut in the middle now, with its length after it, as a long value is.

- `shcl set --write` could replace a whole file with only its own edit and the info block, at exit 0 with `created` on stderr. It happened when other programs saved the same file on Windows, where a file being saved is gone from its path for a moment, and when 2 runs made one missing file at the same time on any system. It could also happen when a disk failed a look at the file. The file is left as it is now, at exit 8. A `set --write` or `fmt --write` that finds its file deleted since the read has the same guard, and so does every library save that finds nothing at the path: a file that turns up before the write is `Changed` (each binding's spelling), and `force` still writes over it.

- On Windows, a save that made a new file could go through while another save had the same file out of its path for a moment. Both saves reported success, but one of the edits was lost. Programs that kept loading and saving one file through the Python library could lose every key that was in it. Saves of one file now wait for each other while they publish, whichever binding they use. They do it with a `.NAME.tmplock` file, which is removed afterward. A load that can't open the file in that moment waits for the save rather than give `NotFound` or `Unreadable`.

- On Windows, `shcl` acted on only part of a stdin pipe that a parent process had left non-blocking (`PIPE_NOWAIT`), at exit 0. `shcl set --write` saved the edits that had arrived, and `shcl fmt -` printed the start of the document. It exits 8 now and writes nothing. On every system, a read of stdin that fails after giving some text exits 8 too.

- On Windows, a Go save over an existing file could read its copy of the file's permissions after Go had freed that memory. The saved file could then lose the mark that lets it follow later permission changes on its folder, and in the worst case the program could crash. It was rare, and took a garbage collection at one exact moment of the save.

- A C++ program built with libc++, the default on macOS and FreeBSD, aborted with `recursive_mutex lock failed` when it read, changed or saved a `Document` while it was exiting, as from the destructor of a static config object. The save was lost. Those calls work until the `Document` itself is destroyed now.

- A create-only save that lost the race to make its file could give `Changed`, whose message says force writes over the file, rather than `Exists`. Its create check found nothing, and it met the other save's file at the changed check. It gives `Exists` there now, in every binding and the C++ interface. Nothing was written either way.

- `upgrade()` and `upgrade_file()` without `from` wrote a file dated before 3.0-9ef where a field sits beside a `- ` or `*` item under one parent, as `x:` with `- a`, `c: 1` and `d: 2`. Those formats read `c` and `d`, and the fresh file gave them `E001` and read nothing there, at exit 0. They now write nothing and name the field lines in `errors_left`, as with `from`, and `shcl upgrade` exits 7. A load with `migrate` counts the lines as lost.

- `upgrade()` and `upgrade_file()` without `from` wrote a file dated before 3.0-9ef where a field sits indented under a `- ` or `*` item, or reaches the items through an index, as `srv[0].tls: on` after `srv:` and `* web`. Those formats read the field, and the fresh file gave it `E001` and read nothing there, at exit 0. They now write nothing and name the line in `errors_left`, and `shcl upgrade` exits 7. A load with `migrate` counts the line as lost.

- A save of a file found to be an older format by its stamp or mtime, such as one stamped `## SHCL format 2.0` or dated in the 2.0 era, put `## SHCL format 3.0` over lines that format read differently, such as `a: x, y`, without converting them, at exit 0. From then on `upgrade` said there was nothing to do, and the old meaning was gone. Every save of a document loaded from such a file, `to_text_keep_lines()` included, now refuses with its own kind, which names the line and `upgrade`: Rust `SaveError::OldFormat`, Go `*SaveOldFormat`, Python `SaveOldFormat`, C `SHCL_SAVE_OLD_FORMAT` with `shcl_old_format_line()`, and C++ `SaveResult::OldFormat`. `shcl set --write`, `fmt --write`, `fmt --check` and `set`'s print exit 7 with the line. After a load with `migrate`, only a line `upgrade` would name refuses. A file `upgrade` leaves alone, or only restamps, such as a 2.0 file that loads clean, saves as before. `unconverted_line()` gives the line from a text and an mtime. Run `shcl upgrade`, or `upgrade_file()`, on the file first.

- A load with `migrate` read a value that reads 2 ways as typed, with nothing said, such as a 1.1 file's `p: a,b` beside a `*` list read as the one string `a,b`, and its save wrote it under this format's stamp, where `upgrade` refuses the same file. The load now gives each such line an `E031` error and counts it lost, and every save refuses with the old-format kind, naming the line. Run `shcl upgrade --from=FORMAT`, or `upgrade_file()` with `from`, or edit the line. A clean 1.x or 2.0 file without `from` reads by these rules, as before.

- A load with `migrate` and a `from` such as `2.0` read a file stamped `## SHCL format 3.0`, a pin such as `3.0-9ef` or beta1's `##    Format   3` as it is, where `upgrade` with the same `from` takes a file that loads with an error as that format. So `p: a,b` above a line in error read as the one string `a,b` with nothing said, and the save wrote `p: "a,b"` at success, after which the list was gone. The load now gives each line the upgrade would rewrite an `E031` error and counts it lost, and every save refuses with the old-format kind, naming the line. Run `shcl upgrade --from=FORMAT`, or `upgrade_file()` with `from`. A clean file with such a stamp reads as before.

- A load with `migrate` and a pin's `from`, such as `3.0-a37`, converted a clean file stamped `## SHCL format 3.0` by that pin's rules, where `upgrade` with the same `from` leaves such a file, since a made-over file names `3.0`. So `p: a,b` read as `[a, b]`, and `t: "a\tb"` with a tab, and the save wrote that at success, so each load and save converted the file again. The load now reads such a file as it is, as the upgrade leaves it. One that loads with an error, or a pin's stamp such as `3.0-a37`, is converted by both, as before.

- `upgrade()` and `upgrade_file()` said there was nothing to upgrade in a file dated in the 3.0-9ef era with a line that is `E001` now, such as `srv(0).tls: on` after `srv:` and `- web`. 3.0-9ef read the field, and these rules read nothing there. They now write nothing and name the line in `errors_left`, with `from` or without, and `shcl upgrade` exits 7. A load with `migrate` counts the line as lost.

- `upgrade()` and `upgrade_file()` wrote `[x]` over the value of a value selector line that made the instance a scalar folds into, so `servers[web].port: 80` beside `* web` became `servers(web).port: [web]`, at exit 0. They now write nothing and name the line in `errors_left`, with `from` or without, and `shcl upgrade` exits 7. A load with `migrate` counts the line as lost.

- `upgrade()` and `upgrade_file()` without `from` split a file dated in the 1.0 to 2.0 eras, with no Format line, where a scalar has a `*` list of it alone, as `k: v` beside `k:` with `* v`. Those formats read one instance, and the upgrade wrote 2 at exit 0. They now write nothing and name the scalar's line in `errors_left`, and `shcl upgrade` exits 7. A load with `migrate` counts the line as lost. With `from` the scalar is still written `[v]`.

- `upgrade()` and `upgrade_file()` left a clean file dated in the 1.0 to 2.0 eras as it was where a line those formats refused, such as `` s(p).h: ``` ``, opens a raw block now, so the fields after it read as the block's body. In a file dated in 3.0-a37's era, a line that didn't tokenize then, such as `` - k: ``` ``, was read as opening no block, as the pins before 3.0-a37 read it. They now write nothing and name the line in `errors_left`, and `shcl upgrade` exits 7. A file whose `from` or stamp names 3.0-a37 is read by 3.0-a37's rules. A load with `migrate` counts those lines as lost.

- `upgrade()` and `upgrade_file()` wrote a file with a line an old format refused, such as `` a b: ``` `` in a 3.0-b10 file or `` 'C:\': ``` `` with `from` 2.0, where these rules open a raw block on that line and that format didn't, so the fields after it became the block's body at exit 0. They now write nothing and name the line in `errors_left`, with `from` or without, and `shcl upgrade` exits 7. A load with `migrate` that knows the format counts those lines as lost.

- A Loose int read of a decimal or `%` value past 2^53 rounded through a double, so it could give a different integer than the text, such as `9007199254740993.0` as 9007199254740992 and `4503599627370496.5` as 4503599627370496. It now rounds from the text's digits, half away from zero, so `9223372036854775807.0` reads as an int too.

- A save wrote a stacked list right before a field's kept `E028` array line of the same value, such as `a:` and `- 1` before `a: [1]` with `b: 0` under it. A reload joined the line to the list, so `b` landed among the items and stopped loading, at exit 0. It happened after a list folded onto an earlier empty `a:`, and after a setter left the list stacked. The list is written in brackets there now, as it is after an empty instance of its name.

- A merge put a comment that a blank set off under a block right above the comments of the field below it, so `comments` gave it as that field's. That happened for a layer's comment under a block it shares with the base, a layer's comment that opens such a block, and a comment over a field the layer replaces. The blank under the comment now stays.

- A merge wrote a layer's comments that open a block it shares with the base right under the base's, with no blank between them, and wrote a line both had there twice. It now does what it does at the top of the file: a blank sets the layer's lines off from the base's, and a line the base already has there isn't written again.

- The `H001` hint on a repeat spelled 2 ways, as in `Order: a` then `order: b`, read like any other repeat. It now lists each spelling and says they're one name, since names ignore case.

- `shcl migrate --from=FORMAT` on a file with no stamp said the file already names its format when that format reads the same as this one, such as `--from=3.0`. It now says that `--from` reads the same as the current format.

- `migrate()` and `migrate_unstamped()` say when the migration couldn't finish, in a new `unfinished` field (each binding's spelling). It's set for text that reads 2 ways or a raw block that never closes, which is when `migrate()` leaves its stamp off, so a program that writes the info block itself after `migrate_unstamped()` can leave the Format line off too. It used to get the same result as a migration that finished.

- `upgrade()`, `upgrade_file()` and `load_file_opts()` with `migrate` keep a raw body from 1.0, 1.1 or 2.0 reading as it did. Those formats took the indent shared by the body's lines off each line, so a body under `~~~sql` whose lines all sat 2 spaces past the fence read without those 2 spaces, and it read with them after the conversion. Such a body is now written under its closing fence's indent with the shared indent taken off. A fence run with a blank other than a space or a tab at its edge, which closed the block then, comes without that blank. `migrate()` without `from` or a Format line leaves such a body as it is and counts it as ambiguous, since the 2.x builds after 2.0 read it as it reads now, so the file isn't stamped and `shcl migrate` exits 7 and names `--from`.

- `upgrade()`, `upgrade_file()` and `load_file_opts()` with `migrate` keep `k: x` and a stacked list of `x` alone as one instance in a file from 1.0 to 3.0-a37. Those formats read the 2 as one, and the conversion read them as 2. The scalar is now written as `[x]`.

- A quote in the middle of a value that never closes kept the rest of the line in the value under 2.x, commas and a `#` included, so `open: don't, stop` was one string. `migrate()` and the conversion from 1.0, 1.1 or 2.0 wrote it as 2, `["don't", stop]`. They write `"don't, stop"` now.

- A quote left open in a 2.x selector, as in `a[b'c].d: 1 # e`, kept a `#` later on the line as text under 1.0, 1.1 and 2.0, so the value was `1 # e`. The conversion from those formats wrote `a("b'c").d: 1 # e`, which reads `1`. It writes `a("b'c").d: "1 # e"` now. `migrate()` without `from` counts such a line as ambiguous and leaves it as written, since the 2.x builds after 2.0 read `1`.

- A blank after a backslash, at the end of a list item or a value, was kept when a 1.0, 1.1 or 2.0 file was converted, where those formats trimmed it. So `dirs: C:\Logs\ , D:\Data\ , x` became `["C:\Logs\ ", "D:\Data\ ", x]` at exit 0, with a space after each folder. It becomes `["C:\Logs\", "D:\Data\", x]` now. At the end of a value or a `*` item, or before a `#`, only a less common blank such as a form feed or a no-break space was kept.

- A comment added above a field, by `set_comment` or as the note a default form leaves on the value it replaced, went above the field's blank line when a line kept for an error sat above the field. So the blank went above that kept line's comments, away from the field. The new comment goes under the blank now, right above the field, in every binding.

- A setter or a merge that rewrites a stacked list kept a blank line from above a comment among its items, so the field's own comment ended up set off from the field and `comments` no longer read it. The comments among the items now go right above the field's line as one run under its own, in every binding.

- `clear_comments` and `comments` on a field took or read the comments above a line kept for an error that sat right above the field, as well as the field's own. Those comments are the kept line's, so they stay now, as a remove of the field leaves them, in every binding.

- A remove that took the last field under a field opened by a line kept for an error, with a misplaced line among the kept lines above it, moved every comment among those lines down with the misplaced line. A comment above a kept field line now stays above it, as when the removed line is cut by hand and the file is formatted.

- A Format line, stamp, or Schema line with a carriage return before it counts, in every binding, as it does in the canonical form, where the carriage return comes off. Such a line naming a newer format got no `H006`, so a save stamped the file `3.0`, and a Schema line there wasn't found until `fmt` rewrote the file. A save that rewrites the line keeps the carriage return.

- `fmt` wrote a comment one level in when a blank line set it off from the comments above and the line under it was a top-level line kept for an error. Any edit put it back at column 0, so the file had 2 forms. It's written at column 0 now, and the save that keeps lines leaves it as written after an edit.

- The same went for such a comment above a kept line that ends a block: `fmt` wrote it one level deeper than the block's lines, and an edit put it back. It's written at the block's level now, on a load as after an edit.

- `set_literal`, `set_literal_default`, `--set-literal`, and the `literal` op refuse text with a `#` outside quotes as not one value, in every binding. They stored only the text before it and reported success, so `x#y` became `x` and `https://a.b/c#frag` lost its fragment. Quote the text, or use `set_string`, to keep a `#` in a value.

- In Go, a zero-value `Document`, such as `var d shcl.Document`, is an empty document at Standard, the same as `New()`. Its first set, read, or merge used to panic. `Merge(nil)` adds nothing, where it used to panic too.

- The Windows setup's uninstall rewrote a machine PATH that had an empty segment, such as a trailing `;`, even when it didn't have a shcl folder in it, and its install dropped the empty segments. It writes only its own segment now, as install.ps1 does.

- install.ps1 ranked `v3.0.0-beta1` above `v3.0.0-beta.2` and `beta.10`, so `-Release dev` installed beta1, and over a beta.2 install it called beta1 the newer. It ranks tags as install.bash does: beta1, beta.2, beta.10, rc1, then the final.

- install.ps1 extracts the drop-in payload with Windows' own `tar`. A GNU tar from Git for Windows, MSYS2, or Cygwin ahead of it on PATH failed the unpack.

- Both installers listed drop-ins in the plan for a release that has none, and the receipt then said twice that there weren't any. The plan lists them only when the release has them, and names the removal of a newer install's drop-ins where it has none. install.bash does the same for the man page and completions.

- install.ps1 downloaded the binary before the sums file, so a release without a `windows-arm64` build failed as an HTTP 404. It reads the signed sums first and says the release has no build for the platform, as install.bash does.

- install.ps1 stopped on a raw registry error, after the files were written, when a policy locks `HKCU\Environment`. The install or uninstall finishes and a note says the PATH wasn't changed. Its plan, notes and receipt go to the console only, where they used to go into the pipeline of a caller that captured the script block.

- `install.bash --help` lists `--help` among its options.

- Under a `TMPDIR` with `..` inside a folder name, such as `tmp sp..x`, install.bash installed, then refused to remove its temp folder and exited 1. Both installers take only a whole `vX.Y.Z` or `vX.Y.Z-suffix` tag, where a tag such as `v2.0.0x` passed before.

- install.bash passed `GITHUB_TOKEN` to curl or wget on the command line, where any local user could read it while the API call ran. curl reads the header from stdin now, and wget from a copy of the user's wgetrc that only they can read.

- Both installers put the new binary in place before the drop-ins, so an install that failed partway, such as on a file where `code/` goes, left the new binary beside the old version's files, on a raw error. Every file is copied in beside its own before any of them replaces what's there, so a failure leaves the old install whole, and one line says what failed.

- install.bash refused to update its own install when `HOME` ended in a slash, and its uninstall left the `~/.local/bin/shcl` link behind. A link into the install counts as its own however `HOME` is written.

- 2 install.bash runs at once into one target staged their files under the same names, so they could leave a binary spliced from 2 releases, or one release's binary beside the other's drop-ins, and one of them could exit 0 on it. A run lays down its files only while it holds a lock in the install folder. A second run stops before it writes and says another install is running. A lock left by a killed run is taken over once that run is gone.

- An install.bash or install.ps1 run that another run finished ahead of, while it downloaded or waited at its prompt, kept the other release's drop-ins, man page and completions beside its own older binary, said the drop-ins were skipped, and exited 0. A plain rerun kept them too. Such a run now stops before it writes and says the install changed after it was read, so the other release stays whole and a rerun plans from what's there. install.ps1 also lays down its files only while it holds a lock in the install folder, as install.bash does.

- A new install.bash system install through sudo under a umask such as 077 that failed or was stopped partway left its lock in the install folder, and every rerun stopped on "another install into /opt/shcl is running (it just started)" until the lock was removed by hand. The lock is read as root now, so a run that fails or is stopped removes it, and a later run takes over a lock whose run is gone.

- On FreeBSD and macOS, an install.bash system install whose install folder was a link to a real folder, under a umask such as 077 or 027, left shcl, its drop-ins and its man page readable by root only, often with no error. The modes are set through the link now, so every user can run it.

- An install.bash system install under a umask such as 077 that stopped after making its folders, such as on a full disk or a Ctrl+C, left /opt, /usr/local/bin and the man1 folder readable by root only when it made them, and a rerun said "installed" and kept them that way. Every user but root lost shcl and anything else in /usr/local/bin. The installer makes its folders 755 now, whatever the umask.

- A setter or a merge that replaced a stacked list put the comments among its items above the field's blank line, so they read as part of the block above. They go right above the field now, with the blank above them.

- When a document was loaded through `nodir/../f.shcl` while `nodir` wasn't there, its save wrote over a file another program made there since. The check compared 2 paths that were resolved at 2 different times. Now it compares bytes.

- A save to `f.shcl/`, `f.shcl/.`, or `f.shcl/..`, or a create-only one, says it's a directory in Rust and C, as in Go and Python. Rust and C said the file changed, or that it was there. `set --write` says the same for a folder swapped in during its wait as for one there from the start, and the C CLI no longer says `Not a directory` for `f.shcl/`.

- The Go library builds for the `js` and `wasip1` wasm targets again. In beta1 it used a system constant those targets don't have.

- A file that re-opens many blocks loads in linear time again. In beta1, 100,000 blocks each named twice took 4 to 5.5 s to load in Go and C, and a kept line before each second instance made it 10 s and more.

- A list that repeats under one name, with comments on its items or between them, loads in linear time. In beta1, a 1 MB file of them took 19 s of CPU in Go and 5 s in C, and one a third as big took 24 s in Python.

- Raw blocks with no field over them, each with a comment above it, load in linear time. In beta1, a 1.1 MB file of them took 6 s of CPU in Go and 3.5 s in C, and one a third as big took 29 s in Python.

- A long list with a comment on every item is written in linear time. In beta1, `shcl fmt` on 60,000 items took about 2 s of CPU in Go and C, and half as many took 39 s in Python.

- A wildcard remove that empties many blocks takes linear time and memory. In beta1, removing `*.b` from 20,000 blocks that an array line opens took 8.6 s of CPU in Go. In C, 10,000 of them, a 170 KB file, took 3.4 GB of memory.

- Merging 2 files that each end in a long run of comments takes linear time. In beta1, 2 files of 40,000 such lines took 4.9 s of CPU in Go, and 2 of 10,000 took 3.5 s in Python.

- In C, checking a document against a fragment that mounts itself takes time that grows with the square of the depth rather than the cube. In beta1, 40 lines each 510 levels deep took 4 s to check in C, but now they take a quarter of a second.

- A `#` outside quotes in a lookup path is refused, as `BadPath`. The path used to end there, so `set --remove='colors#primary'` removed all of `colors` at exit 0. Quote a name that has one, as in `"colors#primary"`.

- When `set_literal` stores a bare value, such as `10:00` or `(5)`, it counts as quoted if a save quotes it, as it does from the other setters. Its `quoted` flag read false before the save and true after it.

- `E003` names the index as written. An index one past the 64-bit range was shown as 18446744073709551615.

- The node cap of `parse_limited` counts comment lines and kept lines too. A file that had only those didn't build any node, so a capped parse of it stored 100 times the file. A cap that's crossed on the last line no longer reports `E020`, since nothing was left to stop.

- A capped parse of a file of blank lines takes about half the memory it did: 16 times the file in Rust, Go and C, and 8 times in Python, where it took 17 to 48. The list of lines was held twice in Rust, grown by doubling in C, and copied for line ends in Python, and Go's stamp reading made a second list.

- On Windows, a Go save to a drive-relative path such as `C:cfg.shcl` made its temp file in the root of the drive, rather than in the drive's current folder beside the file. The save failed for a user who can't write there. The dangling-link walk joined such a path the same way. The temp now goes beside the file, as in the other 3.

- On Windows, a Go or C save to a `\\?\` path with a `.` or `..` part, such as `\\?\C:\cfg\.\a.shcl`, wrote over the file named by the path with those parts taken out, though the save's own checks found nothing there. A save from a parse, or `shcl set --write`, replaced that file at exit 0, and the C CLI's `get` and `fmt` read it. Windows takes neither part out in such a path, so it names no file. Every binding now finds nothing there and the save fails, as in Rust and Python, and the C CLI's `upgrade --write` no longer crashes on it.

- In Go, a save to an empty path said it was a directory, or with `create` that a file was there. It fails as not found now, as in the other 3.

- In Go and C, a duration or size read of a bare number given a unit outside the constants, such as `DurationUnit(99)` in Go, read as 0 with `Good`. It's `BadType` now, as with no unit. A value with its own unit, or a field name that gives one, reads as before.

- In Python, a negative number for `parse_limited()`'s caps, `read_file()`'s `max_bytes`, the format of `backup_file_name()` and `write_backup()`, or `SaveOptions`' `mode` raises `ValueError`, and a value that isn't an int, a bool included, raises `TypeError`. In Go, `ParseLimited`, `ReadFile`, `BackupFileName` and `WriteBackup` panic on one. A mode of -1 made a file anyone could write, a cap of -1 dropped every line, and a format of -1 named a backup `format-v-1`. Rust and C take these unsigned.

- In Python, `set_int`, `set_int_array` and their default forms wrote an int subclass by its own text, so an `(int, Enum)` member, or an `IntEnum` member before Python 3.11, was written as its name, such as `m: Mode.FAST`, and read back as the wrong type, though the set returned `Ok`. They write the number now. `format_float()` raised on a float or int subclass whose `repr()` isn't a number, such as a `(float, Enum)` member, and gives its number now.

- In Python, `format_float()`, `set_float`, `set_float_array` and their default forms rounded a float when the program had set the `decimal` module's precision under 17 digits, so `1234567.89` was written as `1234570` at a precision of 6, though the set returned `Ok`. A small `Emax` or a trap set there made them raise. The limits in the `V005` and `V006` messages and in `generate()`'s comments were rounded too. The program's `decimal` settings don't change any of them now. `format_float()` also rounded an int past 28 digits, and writes it whole now.

## v3.0.0-beta1 - 2026-11-05

This release is format 3. It fixes the 2.x design flaws that heavy use turned up. v4 will keep this format and settle the programming interface.

### Upgrading from 2.x

- Run `shcl upgrade --from-2x FILE` or `shcl migrate --from-2x FILE` once on a 2.x file. A program can call `upgrade_file()` on start.

- A backslash is plain text. Escapes are names between 2 `◉` marks, such as `◉NEWLINE◉`, `◉TAB◉`, and `◉U+200B◉`.

- An array is `[80, 443]` or one `- ` item per line. `*` items and comma lists are gone.

- A selector goes in parens, `site(example.com).root`, and an index is `site(0)`. `[#N]` and `field:[disc]` are gone.

- A bare value may have spaces in it. A bare name starts with a letter. A value in backticks is raw.

- `fmt` and every canonical save keep a value's quotes, and quote one that has whitespace or punctuation.

- A thousands comma makes a value text at Standard and Strict.

- Exit 1 is a usage error only, 7 a save-gate refusal, and 8 a file that can't be read or written.

- Every setter returns a `SetStatus`, and one whose path matches more than one field writes nothing. `write_reason` is now `check_set_path`.

- A Strict load fails the same way from every call that takes a strictness.

- A save refuses a file another program changed since the load. `force` overrides it.

- A failed write gives a `WriteError` with a `WriteStatus` in every binding.

- `shcl set` writes back the lines its edits leave alone. `fmt` still writes the canonical form.

- `shcl --version` prints the build number and the copyright line. The words `version`, `about`, and `donate` are gone.

- The project moved to `github.com/yottacore/shcl`. Old links redirect. The Go import path is `github.com/yottacore/shcl/source/go/v3`.

- Renamed: `format_f64` to `format_float`, Rust's `ZoneSpec` to `Zone`, C's unit names, and Python's `Quote` and `Rules` members. Removed: Go's `Read.OK()` and C's `shcl_get_int`, `shcl_get_float`, and `shcl_get_bool`.

- C++ no longer includes the C interface.

- The Bash and PowerShell wrappers are retired. Call `shcl` directly.

- The installers default to the newest full release, for the current user.

### New

- Saves that keep every line an edit didn't touch, and `save_file_with()` with the `lossy`, `keep_lines`, `force`, `create`, and `mode` options.

- A file that names a newer format is read-only (`newer_format()`).

- `upgrade_file()`, `upgrade()`, `migrate()`, `set_banner()`, the info block, and a Schema line that `check` follows (`read_named_schema()`).

- Status reads for counts, instances, children, lines, kinds, and the Format line, with a `BadPath` status.

- `fields()`, `instance_paths()`, `kind()`, `format_value()`, `format_array()`, `format_diagnostic()`, and `load_and_validate_with()`.

- Duration and size reads and schema types. Octal and binary ints.

- Hints `H005` to `H008`.

- `shcl explain`, `shcl tokens`, `shcl help CMD`, `children`, `paths`, `instances --paths`, `fmt --check`, `--remove`, and the `-default` set flags. A mistyped command or option gets a did-you-mean.

- `ReadFile`, `ParseLimited`, `get_raw_info`, and a `DateTime` alias.

- C: `_to` reads, `shcl_compact`, and an out-of-memory hook. C++ can write.

- A universal macOS binary for macOS 13 and later, a FreeBSD x86_64 binary, and a FreeBSD package. The installers take `--version`.

### Fixed

- Parsing: lines under a skipped line, raw block fences and nesting, carriage returns, the Unicode trim, quotes inside a bare value or selector, `E003`, `E004`, `E007`, `E009`, and `E011` lines kept as written, and diagnostic order and length.

- Reads: wildcards, float and int range, named-month dates, `allowed` on a datetime, and unreadable paths.

- Writes and saves: kept lines moved by a set, a remove or a fold, setter input checks, float rounding, comment order, symlinks, directories, file mode, and long names.

- Merging: layer order, footer comments, and kept lines in a replaced leaf.

- Schema and init: bound messages, `min` above `max`, units on bounds, `init` order and selectors, and schema load errors.

- CLI: `migrate` edge cases, diagnostics under `--layer`, exit codes, flag conflicts, write-op parsing, help and completions, and long values in messages.

- C and C++: leaks, stack use, and `_GNU_SOURCE`.

- Go and Python: copies of diagnostics, UTF-8 checks, close errors, and save messages.

- Windows: file attributes and ACLs, device names, symlinks and long paths in C, and line endings.

- Installers and packages: release picking, uninstall, umask, PowerShell 5.1, glibc and libgcc needs, reproducible packages, and `install-dev.bash` tool checks.

- Performance: formatting, flat-key reads, bulk removes and merges, colon-less lines, and the did-you-mean suggester.

## v2.0.0 - 2026-08-26

This is the first major release since 1.0.0. There are 2 incompatible changes, and both are listed under Changed. Escapes now resolve in field names, so `"a\"b"` and `'a"b'` are one field where they used to be 2. The C++ veneer's `read_datetime` returns the structured value that every other binding's does, and the text form moved to `read_datetime_str`. Canonical output also changes in several cases where the old output lost something or wouldn't settle. So a file reformatted by 2.0 can differ from the same file reformatted by 1.2. Go consumers update the import path to `github.com/jim-collier/shcl/source/go/v2`. Anyone who installed the Go CLI switches to the Rust binary, which is now the only one distributed, as Removed says. Rust and Python consumers change a version constraint and nothing else.

### Added

- A file tier in every binding and the C++ veneer. `LoadFile` and `SaveFile` were added beside the existing text entry points, with a load status of `Clean`, `HadErrors`, `NotFound`, or `Unreadable`, which tells a caller why a load came back thin. The atomic write through a temp file and a rename moved out of the CLIs and into the libraries, so a consumer no longer has to write it again to avoid truncating a config on a full disk. The C binding compiles the whole tier out under `SHCL_NO_FILE_IO` for freestanding builds. A save that creates a file gives it the mode that an ordinary create would, which is `0666` narrowed by the umask. Those are the same bits an editor or a shell redirect would have produced. A save that rewrites an existing file keeps the permission bits it already had.

- `LostCount()`, and a save gate built on it. `SaveFile` refuses to write a document that lost content on load, rather than quietly saving the loss. `SaveFileLossy` is the explicit override. The refusal is a value the caller can act on, which is `SaveError::Refused` in Rust, a `*SaveRefused` error type in Go, `SaveRefused` or `SaveFailed` raised from a `SaveError` base in Python, and `SHCL_SAVE_REFUSED` or `SHCL_SAVE_FAILED` in C. The gate decides before any I/O, so a lost document saved to an unwritable path still reports the refusal rather than the write failure.

- `AuthoredName(path)`, which returns a name as it was written in the source, escapes and all. It's the one accessor that returns source text. Everywhere else, a name is stored, compared, emitted, and listed with its escapes resolved. That's why a round trip of a document that cares about the original spelling needs it.

- A convenience tier named `_or` in every binding, such as `GetIntOr`, `get_int_or`, `shcl_get_int_or`, and `get_or<T>`. Each call returns the value on `Good`, and the caller's fallback otherwise. Rust and Python gained 11 each, and C gained 3, so a routine ported between 2 bindings can no longer keep the call name while silently changing tier.

- `reopen: true` as a schema key, plus `SuppressDeclaredReopens`. A schema declares once that a config is expected to re-open a section in several places, instead of every consumer learning to ignore `H002`.

- Rust gained `Clone`, `FromStr`, and `Display` on `Document` and `Status`, so `println!("{doc}")` prints the canonical form. `FromStr` has `Infallible` as its error, since a Standard parse can't fail. `format_f64` is public, and the float setters use it.

- The C++ veneer gained the calls it was missing. Those are the file tier, per-slot array statuses, a datetime array read, `exists`, `quoted`, and status to text. Go gained a `String` on its load status and the 5 array status reductions. Go and C gained an `ok()` predicate, which the other 2 already had.

- `shcl --lossy` on `set --write`, which is the CLI half of the save gate, and `-v` beside `-V`. A read failure now prints why on stderr in every mode rather than only under `--on-bad=error`, and stdout is byte-identical. `--on-bad=default` and an empty value outside error mode stay quiet on purpose.

- `shcl set --write` creates FILE when nothing is at the path yet, so a first write no longer needs a `touch` before it. `fmt --write` has nothing to format and still reports the file missing. A file that exists but can't be read stays an error in both, since the alternative is writing over something unread.

- A man page and shell completions. `man shcl` documents every subcommand, option, write op, and exit code, and says which options each subcommand takes. The help only hints at that. The bash and zsh completions offer each subcommand only the options it accepts. An option that a subcommand doesn't take is a usage error, so offering it would be wrong. The `.deb` and `.rpm` put the man page and both completions where each tool already looks. The installer symlinks the man page into the target's own `man1` directory, and leaves the completions with the line to enable them.

- The installer gained `--uninstall` (`-Uninstall` on Windows), a sudo pre-check, a working no-terminal guard, and an `export PATH=` line to paste when the install directory isn't on the path.

- Windows executables have the program icon, and the product name, description, version, company, and copyright that the properties panel expects. That goes for both the x86_64 and ARM64 builds and for the setup. The version is read from the build, so it can't drift from what `shcl version` reports.

- Release builds are reproducible. On the pinned toolchain, a build of a given commit gives a byte-identical binary on any machine and from any directory, for all 4 released targets. So the published checksum can be reproduced rather than trusted. The README says so beside the checksum instructions.

- `-Help` on the Windows installer, which lists the same options that the Linux installer's `--help` does. The documented one-line command pipes the script straight into the shell, so there wasn't any file left for `Get-Help` to describe.

### Changed

- **Field names resolve their escapes.** `"a\"b"` and `'a"b'` name one field. Each one used to be a separate field keyed by its own text, so 2 spellings of one name were 2 names, even though the same 2 spellings as values were one string. Names are compared, emitted, and listed with their escapes resolved, and `AuthoredName` still returns the source text. As a result, a line break in a name can be written, since names are emitted through an escaper that writes it as `\n`. A line break in a `[value]` selector is still refused, because that text is stored raw.

- **The C++ veneer's datetime reads swap names.** `read_datetime` returns `Read<Datetime>`, which is the structured value that every other binding's `read_datetime` returns. The text form it used to return is now `read_datetime_str`. The old pair had the names backward compared to the rest of the project. A veneer consumer that calls `read_datetime` gets a compile error rather than a silent change of meaning.

- The author's quotes on a plain string survive the formatter. `ver: "8"` still normalizes to `ver: 8`, since a reader types that value the same either way and the quotes don't mean anything. But a quoted plain string keeps its quotes through `fmt` and `init`. Stripping the quotes left a value unescaped when a downstream language treats it as special, such as `"@null"` or a quoted function reference. The `quoted` read flag exists for that case.

- A quoted by-value selector matches a scalar only. `x["a, b"]` selects a value with a single element whose logical string is `a, b`, rather than matching against the whole display form. A bare selector is unchanged.

- Parsing uses far less memory in every binding, and less time. A 100 MiB document used to take 39x to 72x its size in memory, from 3.8 GB in Rust up to 7.0 GB in C. It now takes 21x to 47x, which is 2.1 GB in Rust, 3.0 in C, 3.3 in Go, and 4.7 in Python. C went from the heaviest binding to among the lightest, and load time is down as much as 40%. Output is byte-identical, since it's the same parse with less kept in memory.

- A line that's malformed in content but sound in position is kept as inert trivia and written back, instead of vanishing. Lines whose position can't be recovered are still dropped and still count toward `LostCount`, which the save gate reads. A line that starts with a BOM is left out on purpose, because emitting it again produces content that the parser reads back as live.

- `shcl set --write` consults the save gate. It used to delete unreadable lines at exit 0 with nothing on stderr. The recorded reason was that a person sees the diagnostics anyway, but that was false at the default strictness, where they don't see anything at all.

- `shcl set -` follows stdin. It reads the piped document when the edits come from options, and starts from an empty base when the ops script is on stdin. The 2 meanings never compete, so nothing that worked before changed.

- The unknown-field sweep runs through a schema fault in a key instead of skipping the whole sweep. It skips only where the fault costs the entry its path, which is `V093` and `V095`.

- `H002` reports at every merged level rather than only the first. A map that's entered again passes the re-open line down to its children.

- A bare `shcl` prints the help and exits 0, the same as `shcl help`, where it used to print the same text and exit 1. The convention is that asking for help succeeds.

- Every setter in the reference is `#[must_use]`, so a discarded write is a compile warning rather than a silent no-op. The other bindings don't have an equivalent annotation. The behavior is unchanged in all 4.

- Performance changes, all measured:
	- The check for whether to quote on emit takes 0.09s on 400k bindings, where it took 0.24s.
	- The setters share one path scan and one tree walk, so 80k writes went from 1.31s to 1.14s.
	- The C binding parses the same corpus in 751 MB and 0.80s, where it took 1332 MB and 1.19s. It also keeps one copy of its output during emit rather than 4.
	- Go went from 660 MB to 593 MB, and from 1.42s to 1.11s.

### Fixed

- Go, Python, and C disagreed with the reference on a quoted selector whose lookup needed the rare fallback scan. They created a node where the reference selects one. The accelerator is meant only to speed things up, so a miss must never change the result. The 3 ports now scan again on a plain miss, as well as on a hit of the wrong kind.

- The C binding's number parsing and formatting followed the host program's locale. Under a locale with a decimal comma, the canonical output differed from the other 3 bindings, every float read came back `BadType`, and the float formatter truncated `1.5` to `1`. Both sites now translate the decimal point themselves. Pinning the locale would have been a side effect on the whole process, which a library shouldn't cause, and it isn't thread-safe.

- A setter accepted a path segment or a by-value selector containing a line break, and wrote a document that parsed back to nothing. Both are refused now. A name escapes the break instead, as Changed says.

- A value with leading or trailing whitespace outside space and tab was truncated on write. The rule that quotes whitespace at the edges now applies to the whole set that all 4 bindings already agreed on.

- `fmt` emptied a line of only whitespace inside a raw block. Once that stopped, it grew a raw block whose body doesn't have any non-blank line by one indent level on every pass, without limit. The common indent is taken from non-blank lines, so such a body doesn't have any indent to strip. The formatter now doesn't add any back, and leaves the body byte-for-byte. Normalizing the line away would also have ended the growth, but a raw block promises verbatim content, so it's the wrong place to throw out a line of non-breaking or ideographic space.

- Merged output wasn't always a formatter fixpoint. An empty binding in the base and a block with the same name in the overlay both survived a merge, but parsing the 2 run together folds them. Merge now uses the parser's own rule for filling an empty binding, so the 2 agree. That also removes the emitter's workaround for the resulting pair, which wrote the fence on the name's line and lost any info string with a `#` in it.

- A line in a raw block body that ended in more than one carriage return wasn't a fixpoint. The load stripped one, the write turned the one left into a line ending, and the reload dropped it. The whole trailing run comes off at load now. A carriage return inside a line is content and still round-trips.

- Python's integer setters range-check against `i64`, so a value no other binding could store is refused rather than written and read back wrong.

- Python's merge and clone walks use explicit stacks. When a document at the documented depth cap was merged from a caller 900 frames deep, it used to run out of interpreter stack past about 485 levels and leave the base document half changed.

- The C++ veneer's `Datetime` move operations left the moved-from value with a view of digits it had given away, so it formatted a fraction it no longer had. The rebind now enforces the invariant, and it can't be bypassed.

- On Windows an in-place write left the file's ACLs, attributes, and alternate data streams behind. A rename puts a new file in place, and everything the old one had outside its contents was lost with it. The write goes through `ReplaceFile` now, which copies them onto the replacement. It falls back to the old replacing move when the file is being created or the merge can't be done. On POSIX the parent directory is synced after the rename, as well as the file before it, so a power cut can no longer lose the rename itself and leave the old content. The spec now lists what a write still can't keep, such as other hard links, POSIX ACLs, extended attributes, and the SELinux label.

- The PowerShell wrapper needed PowerShell 7. It used one operator that older versions don't have, on the line that passes on the binary's exit code, so it failed on the Windows PowerShell 5.1 that comes with the OS. That line is written the long way now, and the wrapper runs on both.

### Removed

- The C++ veneer's `read_datetime_raw`. `read_datetime` does its job now, as Changed says.

- `go install github.com/jim-collier/shcl/source/go/cmd/shcl@latest`. The Go module is only the library now. Its CLI is in a module of its own, and the published module no longer includes it. That CLI was only ever a test fixture for the cross-binding check. It was byte-identical to the reference by design, and it didn't offer anything of its own. The Rust binary is the CLI this project distributes, and it's what the packages, the installers, and `cargo install shcl` all install.

## v1.2.0 - 2026-08-04

### Added

- `shcl about` and `shcl donate` on the CLI, each also written `--about` and `--donate` the way `help` and `version` already are. `about` gives the version, copyright, project home, license, and a short description of what SHCL is. `donate` points at the GitHub Sponsors page.

- `Lines(path)` in each binding's spelling, plus the C++ veneer, which is the plural of `Line(path)`. A repeated field is the case that most needs a line to cite, and the singular returns 0 for it. `Lines` returns every binding's line in file order. Unresolved wildcard slots stay as 0, so the indices still match `Count`.

### Changed

- `help`, `about`, and `donate` print with a blank line above and below, so the block stands clear of the shell prompts on either side of it. Bare `shcl` still prints the same help text without the blank lines, because it's a usage error rather than something asked for. `version` stays a single bare line, so it's still easy to capture.

- A schema fault no longer turns off all data validation. Faults in the `V090`+ range are still reported first and still fail `check --schema`, but the constraints that parsed cleanly now check the document too. So a typo in one constraint can't hide a real violation of another. The unknown-field sweep still needs a schema without any faults, since a dropped constraint would make the fields it declared look unknown. `shcl init` is unchanged, and generation still fails on any fault.

### Fixed

- The C CLI treated an informational flag in a `--set-literal` value as a request for that output, where the other 3 read it as the value. Its option-skip list was missing `--set-literal`, so `shcl get --set-literal -h FILE PATH` printed the help text instead of reading.

- When all of a block header's children were commented out, the formatter gave those comments back one indent level too shallow. When a header without children had comments at the end of the file, they lost their indent completely. A comment written deeper than a block's last binding now stays inside that binding's block at its own depth, in every binding. Comment runs at the binding's own level follow it as before.

## v1.1.0 - 2026-08-04

### Added

- A wildcard `*` in the name position of lookup paths. `Get("indicators.*.period")` reads across children of any name, the way `[*]` reads across instances, with per-slot statuses that line up with `Count` and `Instances`. A schema path can declare an open section, which allows any child name and gives each one the same fields, without listing the names. The setters refuse a wildcard path, but `Remove` on one removes every matching slot. A field whose name is `*` itself can still be reached quoted, as `"*"`.

- Schema fragments. `fragment: <name>` declares a reusable set of ordinary `field:` entries with relative paths, and `inherits: <name>` mounts it at a field's path. Fragments may be recursive or refer to each other, with no depth limit, because validation follows a mount only where the document has nodes. So structures that nest without limit, such as layout trees, validate at any depth, and one fragment can be mounted at several paths instead of copying its fields. `shcl init` expands mounts into the starter config, and stops where a fragment would enter itself again. There are new schema fault codes, `V094` for a bad fragment declaration and `V095` for an `inherits` that doesn't name any declared fragment.

- `QuoteSegment` in every binding and the C++ veneer. It quotes one path segment, so a name that a user typed can safely be put into a lookup path. Without it, a dotted name silently reads as nesting.

- `Children(path)`, which returns child field names in file order, duplicates included. So an open section, used like a map, can be read without scanning `Paths()` for a prefix. The empty path lists the top level.

- `Line(path)`, plus `line` and `quoted` on the read result in Rust, Go, and Python. C keeps its structs of value and status, and gains the `shcl_line` and `shcl_children` accessors. A consumer's own checks can cite the source line, and can tell a quoted value from a bare one, such as `a: "@null"` from `a: @null`.

- `LoadAndValidate(text, schema, strictness)`, which parses and validates in one call. It returns the document with one combined list of diagnostics, so a caller doesn't merge 2 lists by hand and lose half the errors. `ErrorCount()` was also added, to say whether the file had errors.

- A new `H002` hint when a binding merges with an earlier one that isn't next to it. When 2 `table: t` sections written apart silently became one table, that's now visible, and the message names the earlier line. A mention right after the first one, and merges through a selector or an intermediate path, stay silent, since a repeated path written that way is on purpose.

- `check --schema` now drops `H001`, the repeated bare leaf hint, for fields whose schema allows more than one repeat. The schema declares that repeats are how those fields get instances, and the hint was teaching users to ignore hints.

- `SuppressDeclaredRepeats(schema, diags)` in every binding. It drops the repeated field hint for any field whose schema allows more than one instance. It's the same filter that `check --schema` applies, and a program can call it anywhere it has both document diagnostics and a schema.

- `WriteReason(path)`, which returns the reason a write at a path would fail, behind the setters' bare pass or fail. The reason is `BadPath`, `ValueInPath`, `Wildcard`, `NoSuchIndex`, or `TooDeep`. It only checks, and never creates anything.

- `V096`. When a starter config is generated from a schema whose fragments mount each other along several paths, it now reports a schema fault instead of expanding until it runs out of memory.

- `shcl set --write FILE --set PATH=VALUE` writes edits given as options straight back to the file. Before, the only way to save an edit was an op script with tab-separated fields piped in on stdin. That's awkward to write by hand in any shell, and impossible to read once the tabs are invisible. Edits now don't need a pipe or a tab. The options are repeatable and apply in the order given.

- `--set-literal=PATH=TEXT` beside it, for the values that `--set` can't write. A `--set` value is data, so `ports=80, 443` stores one quoted string. The same text through `--set-literal` stores an array of 2 elements, because it goes in as value syntax, the way a file writes it. Both share one ordered list, so the last option to touch a path wins. Raw blocks, a set only when the field is absent, and removal still go in as an op script.

- `SetLiteral` and `SetLiteralDefault` in every binding, as `set_literal` or `shcl_set_literal`, which are the library half of the above. They read their argument the way the parser reads the value half of a line, so a consumer with value text can write it without first working out what kind of value it is. Text with a line break, or a quote that never closes, is rejected rather than written. An unquoted `#` ends the value, as it would in a file. The op script gained a matching `literal` op.

- Starter configs from `shcl init --schema` end with a short footer that names the format and links its home page and spec, so whoever opens the file next can find out what it is and how to edit it. `--no-banner` leaves it out, and `generate` takes the same flag in every binding.

### Changed

- `generate` gained a `no_banner` argument in every binding. Python and the C++ veneer give it a default, but Rust, Go, and C callers must pass it. The flag is negative on purpose. Passing false, zero, or nothing writes the footer, so a caller has to ask to leave it out.

- The Go module's `go` directive dropped from 1.24 to 1.20, which is the tested floor. `strings.CutSuffix` is the newest standard library call it uses. So projects with a pinned toolchain can use the module instead of vendoring the file.

- `shcl set` no longer reads a write-ops script from stdin when any `--set` is given. This only affects a command line that passed both, which used to apply the `--set` values and then the piped ops. Pass the whole edit one way or the other. The 2 `--write` refusals also got their own wording, and each names only the option that clashed, rather than "--layer or --set".

- Top-level nodes that the writer creates now have one blank line between them, as a hand-written file would. Written and generated output changes to match.

- Parsing is faster. The reference no longer copies every line and its indent, and 3 bindings scan paths without building a list of characters for each line. Formatting a large file is roughly 10 percent quicker in the reference, Go, and C, and about 12 percent quicker in Python.

### Fixed

- The canonical formatter no longer loses the author's comment layout in 2 ways. A blank line between regions of only comments survives the round trip. A comment written deeper than the next binding stays with the block it's in, instead of moving to the next field with less indent. It's emitted after that block's last child, at the block's indent.

- A failed strict load is no longer a dead end. The failure includes the parsed document, and Go's `ParseWith` also returns it, not nil, along with the error. The message names the first few diagnostics instead of a bare count.

- `Paths()` no longer hides a node whose name needs quoting, or its subtree. Segments that can't be bare come back quoted and escaped, so every path it returns is a valid lookup path, and the list matches the document.

- A read's raw text is now the value as it was written on its source line, as documented. It used to be the canonical display form, which silently rewrote `^\d{2,3}$` to `^\d{2, 3}$`. Values that don't have a one-line source text keep the display form as a fallback. Those are values the writer built, stacked lists, and raw blocks.

- By-value selectors now apply escape sequences to both sides before comparing, so `["q\"uote"]` finds an instance written `'q"uote'`. Before, the comparison was text against text, and the mismatch was a silent `NotFound`. The writer's placement walk had the same gap, and could create a false second instance.

- Formatting a file could change what it meant. Some values only became final after their siblings were keyed, such as a stacked list that closed onto an earlier instance's value, or a fenced block that filled an empty field that matched an earlier one. Such a value was left beside its match instead of merging. So the file formatted to 2 entries and then reformatted to one, and a read that correctly reported several instances started returning a value.

- An in-place rewrite created its temp file under a predictable name without asking for exclusive creation. So anything already at that name, including a symlink someone else had put there, was written through, and the rename then turned the config itself into a link. The temp file is now created exclusively, and it gets the target's permissions before any data is written to it. So a private config is never readable to anyone else, even briefly.

- Validation against a recursive schema could fail to finish, because a fragment reached from 2 paths was checked again for each path at each level. Each fragment is now checked once per node. The C binding also kept every level's working data until the end, and now it frees that data as it goes.

- Python raised on numerals beyond a few thousand digits where the other bindings report a bad type. Length is checked before conversion now.

- The C date formatter could write past the buffer size it documents when it was given a value that the caller built, rather than one that came from parsing.

- The C++ wrapper's structured date read returned a pointer into the document's storage, so the value dangled once the document was gone. It owns its fractional digits now, which changes what `read_datetime_raw` returns.

- Comments were dropped when documents merged. A section in both layers lost the higher layer's comments, and a write that merged duplicate fields lost any comment under the one that lost. A footer several layers share is now kept once rather than repeated per layer.

- The call that loads and validates in one step ignored a schema that failed to load, so constraints on its broken lines silently vanished. It reports the schema failure now, as `check --schema` does.

- A value or a path that read like `-h` or `--version` printed help or the version and exited successfully. Only a flag in option position counts now, and `--` ends the options so a path may begin with a dash.

- Rewriting a file in place while merging layers folded those layers permanently into it. The combination is refused.

- Generated starter configs didn't always load. A wildcard written with spaces, or with the alternate colon spelling, produced a line that the parser rejects, and a deep chain of fragments produced paths past the nesting limit.

- C had 3 entry points that left working data in documents they don't own, so a long-running program that kept one parsed schema kept growing.

- The Go repeat-hint filter rewrote the caller's list while returning a new one.

- Quoting a name that ends in a backslash produced a path that couldn't be read back.

- Repeat-hint suppression could silence an unrelated field when a schema path ended in a quoted name containing a dot.

- A field name with a null byte in it could match a schema path of 2 segments, and get past the unknown-field check.

- A system install linked the program into a directory that isn't on a normal user's path.

## v1.0.0 - 2026-07-28

This is the first stable release. Semantic versioning now applies to the language, the read and write APIs, and the diagnostic codes, so a breaking change to any of them means 2.0.0.

### Added

- Published packages. Rust is on crates.io as `cargo add shcl`, Python is on PyPI as `pip install shcl`, and the Go module is by tag at `github.com/jim-collier/shcl/source/go`. Binding versions move in lockstep with the product version, so each ecosystem's usual compatible-version operator tracks minor and patch releases without crossing a major version.

- Signed releases. The `sha256sums` file now comes with a detached signature made offline with the project signing key, and both install scripts verify it before trusting any checksum out of that file. The public key is in `shcl-signing.pub`, for checking by hand.

### Changed

- The Windows `user` install moved from `%USERPROFILE%\bin\Shcl` to `%LOCALAPPDATA%\Programs\Shcl`, and adds that directory to `PATH` directly instead of keeping a second copy of the executable one level up.

- `install.bash` now requires `openssl` along with `curl` or `wget`. There isn't a fallback that installs without checking.

- The trademark policy is now built around conformance. An implementation that passes the published corpus may use the name, without asking and without affiliation.

## v1.0.0-rc1 - 2026-07-26

### Added

- Schema validation, with a schema that's itself a plain SHCL file. Every binding has `validate(doc, schema)`, and `shcl check --schema=FILE` reports stable `V###` codes.

- Layered loading, with `merge(base, over)` in every binding, plus repeatable `--layer=FILE` and `--set=PATH=VALUE` overrides on the loading subcommands.

- Generation from a schema. `generate(schema)` and `shcl init --schema=FILE` emit a commented, typed starter config that validates clean against its own schema.

- Installer packages. There's a `.deb` and an `.rpm` for each Linux binary, and a Windows setup, and the release checksums include all of them.

- `paths()` in every binding and the C++ veneer, to list a document's field paths in file order.

- `set --write` rewrites the base file in place, matching `fmt --write`.

- New diagnostics `E016`, for a document nested past the cap of 512 levels, and `E017`, for a value that opens a quote it never closes.

### Changed

- Blank lines between bindings now survive the canonical formatter instead of being discarded. Runs of them collapse to one.

- Every subcommand rejects options it doesn't use instead of silently ignoring them.

- `init` exits 6 on a broken schema, matching `check --schema`, and lists the schema faults.

- Large documents are faster. Merging, inline `[value]` selectors, stacked lists, raw block formatting, and schema suggestions all went from quadratic to linear time. A merge of 32k keys went from 16 seconds to 0.07 in the reference, with byte-identical output.

- C memory use stays flat under many reads or many merges, where it used to grow without limit.

- The Windows installers edit `PATH` in the registry one segment at a time, and keep its type. Installer downloads require https with TLS 1.2 or newer.

- When an internal invariant breaks, the library goes on as well as it can rather than aborting.

- The spec states that lowercase is a field name's canonical spelling.

### Fixed

- A bare section header in a higher layer merged over a base document deleted the whole subtree below it. It now merges. Clearing a leaf from a layer still works.

- A write to an unusable path, such as a wildcard or a missing `[#N]`, reported success and could leave a half-created path behind. Setters now report whether the write applied, and nothing is created unless the whole path is usable.

- `fmt --write` could leave a truncated file if interrupted, and C reported success on a failed write. Both writers are now atomic.

- An in-place write no longer discards what it replaces. The target's permission bits are preserved, and a symlinked config is written through instead of being replaced by a regular file. Any other hard link to the file still keeps the old content, which a rename can't avoid.

- The Writer could create 2 siblings that a second parse would merge, so its output wasn't a formatter fixpoint.

- The bindings checked `shcl set` op values in 4 different ways. All 4 now use the reference's grammar.

- `shcl init --schema` could generate a file that its own schema rejected, and could emit lines that don't parse.

- Go `Validate` aborted the process on a schema path with a `[#N]` selector at or above 2^63.

- Deeply nested documents crashed 3 of the 4 bindings, each at a different depth. The nesting cap catches them at load.

- The C CLI silently capped `--layer` and `--set` at 64 each.

- `shcl.h` didn't compile as a drop-in C++ translation unit under `-Wall -Wextra -Werror`.

- Some README and spec examples named APIs that don't exist.

## v1.0.0-beta2 - 2026-07-21

### Added

- Writer API in every binding, with typed `set_*`, array and `_default` forms, `set_raw`, `remove`, comments, and an empty document constructor. A `shcl set` CLI subcommand reads its edits from an ops script with tab-delimited fields.

- The canonical formatter keeps comments as node trivia rather than throwing them out.

- Stable diagnostic codes, `E###` and `H###`, on `check`. They print as `line N: severity: CODE` on stdout, with the message on stderr.

- Convenience read tier with whole-value fallbacks, `get_*_or` or `default=`, across the bindings.

- `--rawinfo` accessor for a raw block's info string.

- Per-slot statuses on wildcard array reads, plus `--slots` and per-slot `--default` on the CLI.

### Changed

- `check` exits nonzero whenever any error diagnostic is present, not only on strict-load failure.

- Value options accept both `--opt=VALUE` and `--opt VALUE` with a space. `help` and `version` are also accepted as subcommands.

- The bindings behave the same way on a broken pipe, an invalid argument encoding, and running out of memory.

- The dogfood install is now atomic. It writes a temp file in the destination, then renames it over the target.

### Fixed

- Hex integer bounds now read `i64::MIN` correctly and reject out-of-range magnitudes.

- Merge keys are now injective, so distinct arrays and raw blocks can no longer collide.

- Formatting a large document no longer risks a stack overflow, since emit is now iterative.

## v1.0.0-beta1 - 2026-07-15

This is the first tagged pre-release.

### Added

- Language spec and formal grammar (`project/spec.md`, `project/grammar.abnf`).

- Conformance corpus of golden cases that every binding must pass.

- Rust reference parser and the `shcl` CLI (`get`, `fmt`, `check`, `count`, `instances`).

- Independent parsers for Go, C (with a C++ veneer), and Python, each corpus-green.

- Bash wrapper around the CLI, usable as a script or sourced for typed helpers.

- Strictness levels loose, standard, and strict, set per document.

- Raw fenced blocks for verbatim multi-line content.
