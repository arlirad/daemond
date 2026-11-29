# daemond units

`daemond` reads one unit per `*.yaml` file from `/etc/daemond/`. The filename
without `.yaml` is the unit name; there is no `name:` key. A missing directory
or a directory with no units leaves the supervisor resident and idle so PID 1
stays alive. The old `/etc/rc` line format is no longer read.

```yaml
description: OpenSSH daemon
exec: /usr/sbin/sshd
args:
  - -D
  - -e
restart: on-failure        # no | always | on-failure
restart-limit: 3           # 0..16, defaults to 3 when restart is enabled
working-directory: /
environment:
  PATH: /bin:/usr/bin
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

`daemonctl status|start|stop|restart|validate|list` operates on the supervisor
through `/run/daemon.sock`; `list` and `status` report unit names. A unit name
must be shorter than 64 bytes and contain only letters, digits, `.`, `_` and
`-`; a name with whitespace, control bytes or path separators is rejected
instead of being echoed into a reply. The host tests under `tests/` cover the
parser, restart policy, unit-name validation, reply escaping, stop escalation
and control-socket framing.
