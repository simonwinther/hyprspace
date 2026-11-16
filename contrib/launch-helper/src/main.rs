mod ipc;

use std::{
    env,
    ffi::{CString, OsStr, OsString},
    fs, io,
    os::unix::{ffi::OsStrExt, fs::MetadataExt, process::CommandExt},
    path::{Path, PathBuf},
    process::Command,
};

const USAGE: &str = "usage: hyprspace-launch [--context TOKEN | --launch-token TOKEN] -- COMMAND [ARG ...]\n       hyprspace-launch --capture | --status";

fn valid_token(token: &OsStr) -> bool {
    let bytes = token.as_bytes();
    (1..=128).contains(&bytes.len())
        && bytes
            .iter()
            .all(|c| c.is_ascii_alphanumeric() || *c == b'-')
}

// The plugin's launch contexts expire after two minutes.
const LAUNCH_LIFETIME_MS: u64 = 120_000;
const SERVICES: [&str; 3] = ["uwsm-app", "uwsm", "app2unit"];

fn shim_directory(helper: &Path) -> io::Result<PathBuf> {
    Ok(helper
        .parent()
        .ok_or_else(|| io::Error::other("Cannot locate launch shims"))?
        .join("launch-bin"))
}

fn current_paths() -> OsString {
    env::var_os("PATH").unwrap_or_else(|| "/bin:/usr/bin".into())
}

fn same_directory(left: &Path, right: &Path) -> bool {
    left == right
        || fs::canonicalize(left)
            .ok()
            .is_some_and(|left| fs::canonicalize(right).ok() == Some(left))
}

// PATH without this installation's shims, so that nothing a launch starts
// inherits them and forwards its token again.
fn paths_without(shim: &Path, paths: &OsStr) -> io::Result<OsString> {
    env::join_paths(env::split_paths(paths).filter(|p| !same_directory(p, shim)))
        .map_err(io::Error::other)
}

fn launch_paths(shim: &Path, paths: &OsStr) -> io::Result<OsString> {
    let rest = env::split_paths(paths).filter(|p| !same_directory(p, shim));
    env::join_paths(std::iter::once(shim.to_path_buf()).chain(rest)).map_err(io::Error::other)
}

fn monotonic_ms() -> u64 {
    // timespec is plain C data; clock_gettime only writes the one it is given.
    let mut now: libc::timespec = unsafe { std::mem::zeroed() };
    // CLOCK_MONOTONIC is the plugin's std::chrono::steady_clock.
    if unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut now) } != 0 {
        return u64::MAX;
    }
    (now.tv_sec as u64)
        .saturating_mul(1000)
        .saturating_add(now.tv_nsec as u64 / 1_000_000)
}

fn deadline(value: Option<&OsStr>) -> Option<u64> {
    value?.to_str()?.parse().ok()
}

// A launch token still names a pending launch only while it is paired with
// XDG_ACTIVATION_TOKEN, which a launched application consumes and a newer
// activation request replaces, and before the launch expires. Anything else
// was inherited from an earlier launch.
fn fresh(
    token: Option<&OsStr>,
    activation: Option<&OsStr>,
    expires: Option<&OsStr>,
    now: u64,
) -> bool {
    token.is_some_and(|token| valid_token(token) && activation == Some(token))
        && deadline(expires).is_some_and(|expires| expires > now)
}

fn inherited_token() -> Option<OsString> {
    let token = env::var_os("HYPRSPACE_LAUNCH_TOKEN");
    fresh(
        token.as_deref(),
        env::var_os("XDG_ACTIVATION_TOKEN").as_deref(),
        env::var_os("HYPRSPACE_LAUNCH_EXPIRES").as_deref(),
        monotonic_ms(),
    )
    .then_some(token)
    .flatten()
}

// Remove an earlier launch's correlation from a command's environment.
fn forget_inherited_launch(command: &mut Command) {
    if env::var_os("HYPRSPACE_LAUNCH_TOKEN")
        .filter(|s| !s.is_empty())
        .is_some_and(|previous| env::var_os("XDG_ACTIVATION_TOKEN") == Some(previous))
    {
        command.env_remove("XDG_ACTIVATION_TOKEN");
    }
    command
        .env_remove("HYPRSPACE_LAUNCH_TOKEN")
        .env_remove("HYPRSPACE_LAUNCH_EXPIRES");
}

#[derive(Clone, Copy, PartialEq)]
enum Route {
    // A fresh context from the plugin. The payload may be a launcher's shell
    // command line, which reaches a service launcher through PATH.
    Context,
    // A token already routed here. Only a service launcher named directly as
    // the payload still runs through its shim.
    Forwarded,
}

fn launch_command(
    args: &[OsString],
    token: &OsStr,
    helper: &Path,
    route: Route,
) -> io::Result<Command> {
    let shim = shim_directory(helper)?;
    let paths = current_paths();
    let service = Path::new(&args[0])
        .file_name()
        .filter(|name| args[0].as_bytes() == name.as_bytes())
        .filter(|name| SERVICES.iter().any(|service| OsStr::new(service) == *name))
        .map(|name| shim.join(name))
        .filter(|path| valid_token(token) && route == Route::Forwarded && path.exists());
    let mut command = Command::new(service.as_deref().unwrap_or(Path::new(&args[0])));
    command.args(&args[1..]);
    if !valid_token(token) {
        forget_inherited_launch(&mut command);
        command.env("PATH", paths_without(&shim, &paths)?);
        return Ok(command);
    }
    let expires = match route {
        Route::Forwarded => deadline(env::var_os("HYPRSPACE_LAUNCH_EXPIRES").as_deref()),
        Route::Context => None,
    }
    .unwrap_or_else(|| monotonic_ms().saturating_add(LAUNCH_LIFETIME_MS));
    command
        .env("HYPRSPACE_LAUNCH_TOKEN", token)
        .env("XDG_ACTIVATION_TOKEN", token)
        .env("HYPRSPACE_LAUNCH_EXPIRES", expires.to_string())
        .env("HL_INITIAL_WORKSPACE_TOKEN", "")
        .env(
            "PATH",
            match route {
                Route::Context => launch_paths(&shim, &paths)?,
                Route::Forwarded => paths_without(&shim, &paths)?,
            },
        );
    Ok(command)
}

fn original_service(name: &OsStr, helper: &Path) -> io::Result<PathBuf> {
    let paths = env::var_os("PATH").unwrap_or_else(|| "/bin:/usr/bin".into());
    let cwd = env::current_dir().ok();
    let helper_identity = fs::metadata(helper).ok();
    for directory in env::split_paths(&paths) {
        let candidate = if directory.is_absolute() {
            directory.join(name)
        } else if let Some(cwd) = &cwd {
            cwd.join(directory).join(name)
        } else {
            continue;
        };
        let Some(resolved) = fs::canonicalize(&candidate).ok().filter(|p| {
            // Another installation's shims must not forward back into this one.
            p != helper && p.file_name() != Some(OsStr::new("hyprspace-launch"))
        }) else {
            continue;
        };
        let Ok(identity) = fs::metadata(resolved) else {
            continue;
        };
        if !identity.is_file()
            || helper_identity.as_ref().is_some_and(|helper| {
                (identity.dev(), identity.ino()) == (helper.dev(), helper.ino())
            })
        {
            continue;
        }
        let Ok(path) = CString::new(candidate.as_os_str().as_bytes()) else {
            continue;
        };
        if unsafe { libc::access(path.as_ptr(), libc::X_OK) } == 0 {
            return Ok(candidate);
        }
    }
    Err(io::Error::new(
        io::ErrorKind::NotFound,
        format!("cannot find {}", name.to_string_lossy()),
    ))
}

fn desktop_entry(value: &OsStr) -> bool {
    let bytes = value.as_bytes();
    bytes.ends_with(b".desktop") || bytes.windows(9).any(|s| s == b".desktop:")
}

fn payload_offset(name: &OsStr, args: &[OsString]) -> Option<usize> {
    if name == "uwsm" && args.first().map(OsString::as_os_str) != Some(OsStr::new("app")) {
        return None;
    }
    let offset = usize::from(name == "uwsm");
    let split = if args
        .get(offset)
        .is_some_and(|arg| !arg.as_bytes().starts_with(b"-"))
    {
        if name != "app2unit" {
            // UWSM parses options even after the command until its first --.
            return None;
        }
        // An app2unit payload's later -- belongs to that payload.
        0
    } else {
        args.iter().position(|s| s == "--")? + 1
    };
    let command = args.get(split)?;
    (!desktop_entry(command)).then_some(split)
}

fn forward_service(name: &OsStr, args: Vec<OsString>, helper: &Path) -> io::Result<()> {
    let original = original_service(name, helper)?;
    let token = inherited_token();
    let mut command = Command::new(original);
    // The service and everything it starts run without these shims.
    command.env(
        "PATH",
        paths_without(&shim_directory(helper)?, &current_paths())?,
    );
    if token.is_none() {
        forget_inherited_launch(&mut command);
    }
    if let Some((token, split)) =
        token.and_then(|token| Some((token, payload_offset(name, &args)?)))
    {
        command
            .args(&args[..split])
            .arg(helper)
            .arg("--launch-token")
            .arg(token)
            .arg("--")
            .args(&args[split..]);
    } else {
        command.args(args);
    }
    Err(command.exec())
}

fn consume_context(context: &OsStr) -> OsString {
    if valid_token(context) {
        ipc::request(&format!("consume {}", context.to_string_lossy())).into()
    } else {
        OsString::new()
    }
}

fn run() -> io::Result<()> {
    let mut argv = env::args_os();
    let invoked = argv.next().unwrap_or_default();
    let args = argv.collect::<Vec<_>>();
    let helper = env::current_exe()?;
    let name = Path::new(&invoked).file_name().unwrap_or_default();
    if matches!(name.to_str(), Some("uwsm-app" | "uwsm" | "app2unit")) {
        return forward_service(name, args, &helper);
    }
    if args.len() == 1 {
        match args[0].to_str() {
            Some("--capture") => {
                println!("{}", ipc::request("capture"));
                return Ok(());
            }
            Some("--status") => {
                println!("{}", ipc::request("status"));
                return Ok(());
            }
            Some("-h" | "--help") => {
                println!("{USAGE}");
                return Ok(());
            }
            _ => (),
        }
    }
    // Reject malformed command lines before capturing or consuming a one-shot
    // destination. Failed usage must not alter a launcher's pending context.
    let payload = if args
        .first()
        .is_some_and(|arg| arg == "--context" || arg == "--launch-token")
    {
        args.get(2..).unwrap_or_default()
    } else {
        &args[..]
    };
    if payload.len() < 2 || payload[0] != "--" || payload[1].is_empty() {
        return Err(io::Error::new(io::ErrorKind::InvalidInput, USAGE));
    }
    let (token, route) = if args.len() >= 2 && args[0] == "--context" {
        (consume_context(&args[1]), Route::Context)
    } else if args.len() >= 2 && args[0] == "--launch-token" {
        (args[1].clone(), Route::Forwarded)
    } else if args.first().is_some_and(|s| s == "--") {
        (
            consume_context(OsStr::new(&ipc::request("capture"))),
            Route::Context,
        )
    } else {
        (OsString::new(), Route::Context)
    };
    Err(launch_command(&payload[1..], &token, &helper, route)?.exec())
}

fn main() {
    if let Err(error) = run() {
        eprintln!("hyprspace-launch: {error}");
        std::process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_bounded_ascii_tokens_are_accepted() {
        for token in ["token-0123", "A", &"a".repeat(128)] {
            assert!(valid_token(OsStr::new(token)));
        }
        for token in ["", "has space", "new\nline", "é", &"a".repeat(129)] {
            assert!(!valid_token(OsStr::new(token)));
        }
    }

    #[test]
    fn only_paired_unexpired_tokens_are_fresh() {
        let token = Some(OsStr::new("token-1"));
        let later = Some(OsStr::new("2000"));
        assert!(fresh(token, token, later, 1999));
        // The launched application consumed its activation token.
        assert!(!fresh(token, None, later, 1999));
        // A newer activation request replaced it.
        assert!(!fresh(token, Some(OsStr::new("token-2")), later, 1999));
        assert!(!fresh(token, token, later, 2000));
        assert!(!fresh(token, token, None, 0));
        assert!(!fresh(token, token, Some(OsStr::new("soon")), 0));
        assert!(!fresh(None, None, later, 0));
        assert!(!fresh(
            Some(OsStr::new("bad token")),
            Some(OsStr::new("bad token")),
            later,
            0
        ));
    }

    #[test]
    fn shims_leave_and_rejoin_path_once() {
        let shim = Path::new("/opt/hyprspace/launch-bin");
        let paths = OsStr::new("/opt/hyprspace/launch-bin:/usr/bin:/opt/hyprspace/launch-bin:/bin");
        assert_eq!(
            paths_without(shim, paths).unwrap(),
            OsString::from("/usr/bin:/bin")
        );
        assert_eq!(
            launch_paths(shim, paths).unwrap(),
            OsString::from("/opt/hyprspace/launch-bin:/usr/bin:/bin")
        );
        assert_eq!(
            paths_without(shim, OsStr::new("/usr/bin")).unwrap(),
            OsString::from("/usr/bin")
        );
    }

    #[test]
    fn launcher_payload_boundaries_remain_native() {
        let offset = |name: &str, args: &[&str]| {
            payload_offset(
                OsStr::new(name),
                &args.iter().map(OsString::from).collect::<Vec<_>>(),
            )
        };
        assert_eq!(offset("uwsm-app", &["-s", "a", "--", "app", "--"]), Some(3));
        assert_eq!(offset("uwsm", &["app", "--", "app"]), Some(2));
        assert_eq!(offset("uwsm", &["stop", "--", "app"]), None);
        assert_eq!(offset("uwsm-app", &["app", "--", "arg"]), None);
        assert_eq!(offset("app2unit", &["app", "--", "arg"]), Some(0));
        assert_eq!(offset("app2unit", &["--", "app"]), Some(1));
        assert_eq!(offset("app2unit", &["--", "app.desktop:NewWindow"]), None);
        assert_eq!(offset("app2unit", &["--unknown"]), None);
        assert_eq!(offset("app2unit", &["--"]), None);
    }
}
