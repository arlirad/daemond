# daemond units

`daemond` reads one unit per `*.yaml` file from `/etc/daemond/`. The filename
without `.yaml` is the unit name; there is no `name:` key. A missing directory
or a directory with no units leaves the supervisor resident and idle so PID 1
stays alive. The old `/etc/rc` line format is no longer read. This repository
builds both the supervisor and its `daemonctl` client.

Units may also be installed under `/etc/daemond/disabled/`. A package can ship
a unit there so it is available without being started: the supervisor loads it,
lists it in `daemonctl status` with `state=disabled`, and leaves it stopped
until the user runs `daemonctl enable NAME`. Disabling a running unit stops it
and moves its file back to `/etc/daemond/disabled/`, so the choice survives a
reboot. The two directories must not contain the same unit name; a duplicate
rejects the whole configuration instead of picking one silently.

```yaml
description: OpenSSH daemon
exec: /usr/sbin/sshd
args:
  - -D
  - -e
restart: on-failure        # no | always | on-failure
restart-limit: 3           # 0..16, defaults to 3 when restart is enabled
working-directory: /
tty: /dev/ttv0            # optional controlling terminal
ready-file: /run/app.ready # optional: dependents wait for this file
provides:                 # group aliases other units can order after
  - network
after:                    # ordering only: start after these units/groups
  - devices
environment:
  PATH: /bin:/usr/bin
```

`after:` names either a unit or a group alias some unit `provides:`. The
service is started only once every matching unit has been started and, when
it declares `ready-file:`, has created that file - so a unit whose
initialisation is asynchronous can announce readiness explicitly. A
prerequisite that never becomes ready stops blocking after ten seconds, with
a warning, so one broken unit cannot wedge the boot. Unknown names and
ordering cycles reject the whole configuration.

`tty:` starts the service the way a getty runs: in a new session, with the
named `/dev` node as its controlling terminal and as stdin, stdout and stderr.
Without it the service keeps the supervisor's terminal and process group.

One unit per virtual terminal gives each VT its own shell:

```yaml
# /etc/daemond/getty-ttv1.yaml
description: Shell on ttv1
exec: /bin/zsh
args:
  - -f
  - -i
tty: /dev/ttv1
restart: always
```

The parser accepts a controlled YAML subset: comments, `key: value` maps,
block lists and maps introduced by `args:` and `environment:`, and single- or
double-quoted scalars. A scalar counts as quoted only when its first non-blank
character is `'` or `"` and its matching closing quote is the last character
of the value; otherwise quotes and apostrophes are ordinary characters. So
`description: it's fine` keeps its apostrophe and an unterminated quote such as
`args: - 'tis plain` is a plain scalar. Inside a quoted scalar `#` is literal,
`''` is an apostrophe in single quotes, and `\\`, `\"`, `\n`, `\t` and `\r` are
escapes in double quotes. Outside quotes a `#` starts a comment only at the
start of a line or after a blank, so `exec: /bin/true # comment` stores
`/bin/true`. Tabs, anchors, flow collections, multi-document files and unknown
keys are rejected. A rejected unit stops startup with the file and
line in the log; it is never silently ignored. A repeated key keeps its last
value, so `restart: on-failure` followed by `restart: always` restarts after
successful exits as well; `failure_only` is derived from that effective policy.
A repeated `exec` is rejected because a unit must name exactly one program.
A unit file must be read in full: a read error, an embedded NUL byte, an
overlong line (more than 511 bytes) or a failed close rejects the unit, so a
truncated file is never loaded with the fields parsed before the fault. A final
line without a trailing newline is a complete line and is accepted; a
zero-length file is rejected because it has no `exec`.

`daemonctl status|start|stop|restart|validate|list|enable NAME|disable NAME`
operates on the supervisor through `/run/daemon.sock`; `list` and `status`
report unit names. `enable` and `disable` move a unit between the enabled and
disabled directories and reconcile the running service immediately. `start`
only starts units that are not disabled, and a supervisor whose only units are
disabled stays resident so one can be enabled later. A unit name must be
shorter than 64 bytes and contain only letters, digits, `.`, `_` and `-`; a
name with whitespace, control bytes or path separators is rejected instead of
being echoed into a reply. The host tests under `tests/` cover the parser,
restart policy, unit-name validation, reply escaping, stop escalation,
enable/disable file transitions and control-socket framing.
