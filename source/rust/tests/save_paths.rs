// SPDX-License-Identifier: MIT
// Copyright © 2026 Jim Collier [ID: 2უNაɘ«҂թȹɤξπ๙¿ձϖ]

//! The save's changed check, by every spelling of the load's path. Its own
//! test binary, since it changes the working folder, which libtest's other
//! threads share.

mod common;

use common::test_id;
#[cfg(windows)]
use shcl::SaveOptions;
use shcl::{Document, FileStatus, SaveError};

/// One file gives one answer however its path is spelled: bare, `./`,
/// absolute, through a link, in a folder made after the load, through `..`
/// under a folder made after it, or by another hard link. The check reads the
/// bytes at the save path, so a file the document never read, such as the same
/// name from another working folder, is refused too. A FIFO swapped in gets
/// the write's own refusal rather than a wait, and a file the check can't read
/// is a change. Nothing at the path is no change, so a file gone since the
/// load is written back (2026110312163201, 2026110312163202,
/// 2026110613470307, 2026110907535001).
#[cfg_attr(miri, ignore = "starts a process")]
#[test]
fn a_changed_check_knows_its_file_by_any_spelling() {
	let _id = test_id("detpn");
	let dir = std::env::temp_dir().join(format!("shcl-save-paths-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	std::fs::create_dir_all(dir.join("sub")).unwrap();
	let back = std::env::current_dir().unwrap();
	std::env::set_current_dir(&dir).unwrap();
	let abs = |name: &str| dir.join(name).to_str().unwrap().to_string();
	let read = |p: &str| std::fs::read_to_string(p).unwrap();
	let changed = |p: &str| {
		Err(SaveError::Changed {
			path: p.to_string(),
		})
	};

	// A bare name, gone since the load, is written back, since nothing there
	// is no bytes to lose (2026110907535001).
	std::fs::write("i.shcl", "a: 1\n").unwrap();
	let (mut gone, _) = Document::load_file("i.shcl");
	std::fs::remove_file("i.shcl").unwrap();
	assert_eq!(gone.save_file("./i.shcl"), Ok(()));
	assert_eq!(read("i.shcl"), "a: 1\n## SHCL format 3.0\n");

	// A bare name made where the load found nothing, saved by any spelling.
	let (mut fresh, st) = Document::load_file("h.shcl");
	assert_eq!(st, FileStatus::NotFound);
	let _ = fresh.set_int("a", 1);
	std::fs::write("h.shcl", "b: 2\n").unwrap();
	assert_eq!(fresh.save_file("h.shcl"), changed("h.shcl"));
	assert_eq!(fresh.save_file("./h.shcl"), changed("./h.shcl"));
	assert_eq!(fresh.save_file(&abs("h.shcl")), changed(&abs("h.shcl")));
	assert_eq!(read("h.shcl"), "b: 2\n");

	// Relative at the load, absolute at the save, and the other way round.
	std::fs::write("sub/l.shcl", "a: 1\n").unwrap();
	let (mut rel, _) = Document::load_file("sub/l.shcl");
	let (mut full, _) = Document::load_file(&abs("sub/l.shcl"));
	std::fs::write("sub/l.shcl", "a: 9\n").unwrap();
	assert_eq!(
		rel.save_file(&abs("sub/l.shcl")),
		changed(&abs("sub/l.shcl"))
	);
	assert_eq!(full.save_file("sub/l.shcl"), changed("sub/l.shcl"));
	assert_eq!(read("sub/l.shcl"), "a: 9\n");

	// A folder made after the load.
	let (mut later, st) = Document::load_file("new/n.shcl");
	assert_eq!(st, FileStatus::NotFound);
	std::fs::create_dir("new").unwrap();
	std::fs::write("new/n.shcl", "b: 2\n").unwrap();
	assert_eq!(
		later.save_file(&abs("new/n.shcl")),
		changed(&abs("new/n.shcl"))
	);
	assert_eq!(read("new/n.shcl"), "b: 2\n");

	// Through a link to the folder, with nothing there at the load.
	#[cfg(unix)]
	{
		std::os::unix::fs::symlink("sub", "ln").unwrap();
		let (mut linked, _) = Document::load_file("ln/k.shcl");
		std::fs::write("sub/k.shcl", "b: 2\n").unwrap();
		assert_eq!(linked.save_file("sub/k.shcl"), changed("sub/k.shcl"));
		assert_eq!(read("sub/k.shcl"), "b: 2\n");
	}

	// The same name from another working folder is another file, one the
	// document never read, so a save over it is refused.
	std::fs::write("m.shcl", "a: 1\n").unwrap();
	let (mut moved, _) = Document::load_file("m.shcl");
	std::env::set_current_dir("sub").unwrap();
	std::fs::write("m.shcl", "z: 0\n").unwrap();
	assert_eq!(moved.save_file("m.shcl"), changed("m.shcl"));
	assert_eq!(read("m.shcl"), "z: 0\n");
	std::env::set_current_dir(&dir).unwrap();

	// `.` and a doubled separator under a folder made after the load name no
	// other file (2026110314240418, on Windows too since 2026110408432594).
	for (dir, load, save) in [
		("dn", "dn/./d.shcl", "dn/d.shcl".to_string()),
		("dd", "dd//d.shcl", abs("dd/d.shcl")),
	] {
		let (mut odd, _) = Document::load_file(load);
		std::fs::create_dir(dir).unwrap();
		std::fs::write(format!("{dir}/d.shcl"), "b: 2\n").unwrap();
		assert_eq!(odd.save_file(&save), changed(&save), "{load} then {save}");
		assert_eq!(read(&format!("{dir}/d.shcl")), "b: 2\n");
	}

	#[cfg(unix)]
	{
		use shcl::WriteStatus;
		use std::os::unix::fs::PermissionsExt;
		// A missing folder named with `..` is refused, as the kernel refuses
		// it, rather than canceled as text. Windows cancels it itself.
		let (mut through, _) = Document::load_file("q2.shcl");
		assert!(through.save_file("nodir/../q.shcl").is_err());
		assert!(!std::path::Path::new("q.shcl").exists());
		// Loaded through it while it's missing, saved through it once another
		// program made the folder and the file.
		let (mut later_up, st) = Document::load_file("nodir/../q.shcl");
		assert_eq!(st, FileStatus::NotFound);
		std::fs::create_dir("nodir").unwrap();
		std::fs::write("q.shcl", "b: 2\n").unwrap();
		assert_eq!(
			later_up.save_file("nodir/../q.shcl"),
			changed("nodir/../q.shcl")
		);
		assert_eq!(read("q.shcl"), "b: 2\n");
		// 2 hard links are 2 paths to one set of bytes.
		std::fs::write("h1.shcl", "a: 1\n").unwrap();
		std::fs::hard_link("h1.shcl", "h2.shcl").unwrap();
		let (mut hard, _) = Document::load_file("h1.shcl");
		std::fs::write("h2.shcl", "a: 9\n").unwrap();
		assert_eq!(hard.save_file("h1.shcl"), changed("h1.shcl"));
		assert_eq!(read("h1.shcl"), "a: 9\n");
		// A FIFO swapped in is refused as the write refuses it, with no wait.
		std::fs::write("f.shcl", "a: 1\n").unwrap();
		let (mut fifo, _) = Document::load_file("./f.shcl");
		std::fs::remove_file("f.shcl").unwrap();
		let made = std::process::Command::new("mkfifo")
			.arg("f.shcl")
			.status()
			.unwrap();
		assert!(made.success());
		match fifo.save_file("./f.shcl") {
			Err(SaveError::Io(e)) => assert_eq!(e.status, WriteStatus::NotRegular),
			other => panic!("a FIFO saved as {other:?}"),
		}

		// A file the check can't read, since another program wrote it and
		// took the read bit off, is a change. Root reads it anyway, so it's
		// only asked where the read fails.
		std::fs::write("p.shcl", "a: 1\n").unwrap();
		let (mut shut, _) = Document::load_file("./p.shcl");
		std::fs::write("p.shcl", "a: 9\n").unwrap();
		std::fs::set_permissions("p.shcl", std::fs::Permissions::from_mode(0o200)).unwrap();
		if std::fs::File::open("p.shcl").is_err() {
			assert_eq!(shut.save_file("./p.shcl"), changed("./p.shcl"));
		}
		std::fs::set_permissions("p.shcl", std::fs::Permissions::from_mode(0o600)).unwrap();
		assert_eq!(read("p.shcl"), "a: 9\n");
	}

	std::env::set_current_dir(back).unwrap();
	let _ = std::fs::remove_dir_all(&dir);
}

/// A `\\?\` path with a `.` or `..` part names no file on windows, which folds
/// neither there, so a load finds nothing and every save to it fails, with the
/// file beside it left as it was. Go and C folded them for the write and wrote
/// over that file (2026120813202613, 2026120813203719). Elsewhere the kernel
/// folds them too.
#[cfg(windows)]
#[cfg_attr(miri, ignore = "calls the OS")]
#[test]
fn a_verbatim_path_with_a_dot_part_names_no_file() {
	let _id = test_id("dgbye");
	let was = "a: 1\nb: x\n";
	for (k, sp) in [r"\.\", r"\sub\..\"].into_iter().enumerate() {
		let dir = std::env::temp_dir().join(format!("shcl-verbatim-{}-{k}", std::process::id()));
		let _ = std::fs::remove_dir_all(&dir);
		std::fs::create_dir_all(dir.join("sub")).unwrap();
		let f = dir.join("a.shcl");
		std::fs::write(&f, was).unwrap();
		let p = format!(
			r"\\?\{}{sp}a.shcl",
			std::path::absolute(&dir).unwrap().display()
		);
		let (mut loaded, st) = Document::load_file(&p);
		assert_ne!(st, FileStatus::Clean, "{sp}: load read a file");
		let _ = loaded.set_string("c", "2");
		let force = SaveOptions {
			force: true,
			..SaveOptions::default()
		};
		let create = SaveOptions {
			create: true,
			..SaveOptions::default()
		};
		let rows: [(&str, bool); 7] = [
			("parse", Document::parse("c: 2\n").save_file(&p).is_err()),
			("load", loaded.save_file(&p).is_err()),
			(
				"force",
				Document::parse("c: 2\n")
					.save_file_with(&p, &force)
					.is_err(),
			),
			(
				"create",
				Document::parse("c: 2\n")
					.save_file_with(&p, &create)
					.is_err(),
			),
			(
				"keep lines",
				Document::parse("c: 2\n").save_file_keep_lines(&p).is_err(),
			),
			("atomic", shcl::write_file_atomic(&p, "c: 2\n").is_err()),
			("upgrade", shcl::upgrade_file(&p, None, true).is_err()),
		];
		for (name, refused) in rows {
			assert!(refused, "{sp} {name}: no error");
		}
		assert_eq!(
			std::fs::read_to_string(&f).unwrap(),
			was,
			"{sp}: a.shcl changed"
		);
		assert_eq!(
			std::fs::read_dir(&dir).unwrap().count(),
			2,
			"{sp}: left more than a.shcl and sub"
		);
		std::fs::remove_dir_all(&dir).unwrap();
	}
}
