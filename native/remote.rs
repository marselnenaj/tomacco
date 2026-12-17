#![cfg_attr(not(test), deny(clippy::unwrap_used))]
use crate::{core::*, jobs, toolchain as tc};
use serde_json::{Value, json};
use std::{
    fs,
    path::{Component, Path},
};

pub const RSYNC_SSH_COMMAND: &str =
    "ssh -o BatchMode=yes -o ConnectTimeout=10 -o ForwardAgent=no -o ClearAllForwardings=yes";

pub fn listing() -> Result {
    let value = read_json(&home()?.join("remotes.json"), Some(json!({})))?;
    if !value.is_object() {
        return Err(Error::new(
            "invalid_settings",
            "remotes.json must be an object",
        ));
    }
    Ok(value)
}
pub fn workspace(name: &str) -> Result {
    listing()?.get(name).cloned().ok_or_else(|| {
        Error::new(
            "remote_not_found",
            format!("Unknown remote workspace: {name}"),
        )
    })
}
fn ssh_argv_with_binary(ssh_bin: &str, host: &str, command: &str) -> Vec<String> {
    argv(&[
        ssh_bin,
        "-o",
        "BatchMode=yes",
        "-o",
        "ConnectTimeout=10",
        "-o",
        "ForwardAgent=no",
        "-o",
        "ClearAllForwardings=yes",
        "--",
        host,
        command,
    ])
}
pub fn ssh(config: &Value, command: &str) -> Result<Vec<String>> {
    Ok(ssh_argv_with_binary(
        &tc::find("ssh")?,
        s(config, "host"),
        command,
    ))
}
pub fn rsync_fetch_argv(rsync_bin: &str, remote_spec: String, dest: &Path) -> Vec<String> {
    vec![
        rsync_bin.to_owned(),
        "-rt".into(),
        "--no-links".into(),
        "--no-specials".into(),
        "--no-devices".into(),
        "--protect-args".into(),
        "-e".into(),
        RSYNC_SSH_COMMAND.into(),
        remote_spec,
        dest.to_string_lossy().into_owned(),
    ]
}
pub fn rsync_sync_argv(
    rsync_bin: &str,
    excludes: &[&str],
    local_src: String,
    remote_dst: String,
) -> Vec<String> {
    let mut args = vec![
        rsync_bin.to_owned(),
        "-rtz".into(),
        "--safe-links".into(),
        "--no-specials".into(),
        "--no-devices".into(),
        "--protect-args".into(),
    ];
    for ex in excludes {
        args.push(format!("--exclude={ex}"));
    }
    args.push("-e".into());
    args.push(RSYNC_SSH_COMMAND.into());
    args.push(local_src);
    args.push(remote_dst);
    args
}
pub fn handle(op: &str, a: &Value) -> Result {
    let name = s(a, "name");
    if op == "remote.list" {
        return listing();
    }
    if op == "remote.configure" {
        identifier(name, "workspace", Some("[A-Za-z0-9_-]{1,40}"))?;
        identifier(
            s(a, "host"),
            "SSH host",
            Some("[A-Za-z0-9][A-Za-z0-9_.@:-]{0,200}"),
        )?;
        let directory = s(a, "directory");
        if !directory.starts_with('/') || directory.contains(['\n', '\0']) {
            return Err(Error::new(
                "invalid_path",
                "Specify the absolute workspace directory on the Mac",
            ));
        }
        let lock = Lock::open(&home()?.join("remotes.lock"))?;
        lock.acquire(false)?;
        let mut values = listing()?;
        values[name] = json!({"host":s(a,"host"),"directory":directory});
        atomic_json(&home()?.join("remotes.json"), &values)?;
        return Ok(json!({"name":name,"host":s(a,"host"),"directory":directory}));
    }
    let config = workspace(name)?;
    let directory = s(&config, "directory");
    let host = s(&config, "host");
    match op {
        "remote.check" => tc::run(
            &ssh(
                &config,
                "uname -s && xcodebuild -version && xcrun simctl list devices available --json",
            )?,
            30,
            None,
            true,
        ),
        "remote.run" => {
            let command = format!(
                "cd -- {} && exec {}",
                shell_quote(directory),
                shell_join(&strings(&a["argv"]))
            );
            jobs::submit(
                &format!("Mac · {name}"),
                json!({"steps":[{"argv":ssh(&config,&command)?}],"cwd":home()?,"timeout":n(a,"timeout"),"env":tc::environment()?}),
            )
        }
        "remote.sync" => {
            let rsync = tc::which("rsync").ok_or_else(|| {
                Error::new(
                    "tool_missing",
                    "Install rsync to synchronize Mac workspaces",
                )
            })?;
            let root = path(s(a, "path"), true, true)?;
            let sync_argv = rsync_sync_argv(
                &rsync.to_string_lossy(),
                &[
                    ".git",
                    ".env*",
                    ".gradle",
                    "node_modules",
                    "build",
                    ".dart_tool",
                ],
                format!("{}/", root.display()),
                format!("{host}:{directory}/"),
            );
            jobs::submit(
                &format!("Sync Mac · {name}"),
                json!({"steps":[{"argv":ssh(&config,&format!("mkdir -p -- {}",shell_quote(directory)))?},{"argv":sync_argv}],"cwd":root,"timeout":900}),
            )
        }
        "remote.fetch" => {
            let rsync =
                tc::which("rsync").ok_or_else(|| Error::new("tool_missing", "Install rsync"))?;
            let remote = s(a, "remote_path");
            let relative = Path::new(remote);
            if relative.is_absolute()
                || relative.components().any(|c| c == Component::ParentDir)
                || remote.contains('\n')
            {
                return Err(Error::new(
                    "invalid_path",
                    "Select an artifact relative to the remote workspace",
                ));
            }
            let dest = output_path(s(a, "path"))?;
            let parent = dest.parent().ok_or_else(|| {
                Error::new(
                    "invalid_path",
                    "Destination path must have a parent directory",
                )
            })?;
            fs::create_dir_all(parent)?;
            let fetch_argv = rsync_fetch_argv(
                &rsync.to_string_lossy(),
                format!("{host}:{directory}/{remote}"),
                &dest,
            );
            jobs::submit(
                "Download Mac artifact",
                json!({"steps":[{"argv":fetch_argv,"artifacts":[dest]}],"cwd":home()?,"timeout":900}),
            )
        }
        _ => Err(Error::new("operation_not_found", op)),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ssh_disables_agent_and_port_forwardings() {
        let args = ssh_argv_with_binary("/usr/bin/ssh", "build-mac", "uname -s");
        assert!(args.windows(2).any(|w| w == ["-o", "BatchMode=yes"]));
        assert!(args.windows(2).any(|w| w == ["-o", "ConnectTimeout=10"]));
        assert!(args.windows(2).any(|w| w == ["-o", "ForwardAgent=no"]));
        assert!(
            args.windows(2)
                .any(|w| w == ["-o", "ClearAllForwardings=yes"])
        );
        let sep = args.iter().position(|a| a == "--").unwrap();
        assert_eq!(args[sep + 1], "build-mac");
        assert_eq!(args[sep + 2], "uname -s");
    }

    #[test]
    fn rsync_fetch_forbids_archive_links_devices_and_specials() {
        let args = rsync_fetch_argv(
            "/usr/bin/rsync",
            "build-mac:/Users/me/app/out.zip".into(),
            Path::new("/tmp/out.zip"),
        );
        assert!(!args.iter().any(|a| a == "-a" || a == "-az"));
        assert!(args.iter().any(|a| a == "-rt"));
        assert!(args.iter().any(|a| a == "--no-links"));
        assert!(args.iter().any(|a| a == "--no-specials"));
        assert!(args.iter().any(|a| a == "--no-devices"));
        assert!(args.iter().any(|a| a == "--protect-args"));
        let e_pos = args.iter().position(|a| a == "-e").unwrap();
        assert!(args[e_pos + 1].contains("ForwardAgent=no"));
        assert!(args[e_pos + 1].contains("ClearAllForwardings=yes"));
    }

    #[test]
    fn rsync_sync_uses_safe_links_and_hardened_ssh() {
        let args = rsync_sync_argv(
            "/usr/bin/rsync",
            &[".git"],
            "/tmp/src/".into(),
            "build-mac:/Users/me/src/".into(),
        );
        assert!(!args.iter().any(|a| a == "-a" || a == "-az"));
        assert!(args.iter().any(|a| a == "-rtz"));
        assert!(args.iter().any(|a| a == "--safe-links"));
        assert!(args.iter().any(|a| a == "--no-specials"));
        assert!(args.iter().any(|a| a == "--no-devices"));
        let e_pos = args.iter().position(|a| a == "-e").unwrap();
        assert!(args[e_pos + 1].contains("ForwardAgent=no"));
        assert!(args[e_pos + 1].contains("ClearAllForwardings=yes"));
    }
}
