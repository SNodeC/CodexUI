# CodexManager

CodexManager (`codex-manager`) manages independent Codex profiles and opens a separate native CodexUI process for each one. It is built and installed alongside `codex-ui`. Each profile has its own `CODEX_HOME`, endpoints, service identities, window title, accent and Qt settings. Conversations, projects, sections and inference remain owned by the existing app-server and CodexUI implementations.

![CodexManager with three disposable demonstration profiles.](../media/codex-manager-overview.png)

[Qualification and implementation record](../qualification/codexmanager-2026-10-16.md), including validation limits and screenshot provenance.

## Start

Build `codex-manager` and `codex-ui` using the repository's normal CMake configuration, or install both through the normal install target. The manager requires Qt Widgets and Qt Network. Managed processes require Linux systemd user services and `flock`; remote management additionally requires the OpenSSH client. Provide the AISuite `codex-bridge` and selected Codex executable on their respective hosts. Listening deployments also require `codex-controller` on the Manager host. A source build of the manager prefers its sibling `codex-ui` when creating a profile.

```bash
codex-manager
```

Choose **New profile**, give it a name and choose its home and accent. Keep the defaults for a local bridge with a bridge-owned stdio app-server, or configure the two links independently in **Bridge** and **App-server**. Register an existing local home through **Choose an existing local Codex home**. Saving a registration does not create its home or copy authentication.

Use **Check installed transports** in **Local tools** or in the browser editor after changing an executable or its ownership. The manager reads the local tools’ native help asynchronously. Both editors use the same result. Opening the browser editor or typing a path does not run that program. Checking, saving and starting can execute local tools, so enter only trusted paths.

A listening deployment needs both CodexUI and the readiness client. Private stdio works without a readiness client and requires a bridge with frontend stdio support. The manager checks a locally owned bridge on this machine. SSH-managed components validate their actual configuration on the target host at launch. External owners remain responsible for their services. TLS certificate paths belong to the bridge host; the client CA path belongs to the manager/UI host. SNI selects the bridge server name; certificate-chain trust uses the existing transport implementation. SNI alone does not establish hostname verification. Configure valid IPv6 or Bluetooth addresses when choosing those transports. The current app-server provider supports stdio and Unix/IPv4/IPv6 WebSockets; its WebSocket path is `/`.

Use **Account / Sign in** on a profile card or its Details page to authenticate that profile. **Details → Setup & startup** also supplies host-specific fallback commands for browser login, device-code login, account status and logout. Starting a locally managed owner creates a missing home with owner-only permissions. The optional shared-instructions choice links an existing local `~/.codex/AGENTS.md` only when the profile has no existing `AGENTS.md`. Prepare remote directories on their host using the displayed commands; interactive manager authentication works through a reachable bridge regardless of process ownership.

For a listening bridge, **Start & open** checks the owners, starts missing managed components in dependency order, waits for bridge protocol/provider readiness, and reads the account state. A signed-out profile stays at setup so it can be authenticated first. Click **Open CodexUI** explicitly to browse without signing in; model requests require the appropriate credentials. **Show CodexUI** activates the profile's existing window. Each UI process retains its own event loop and existing session runtime. Readiness monitoring uses the existing bridge client as an observer and releases control before launching the UI.

Every CodexUI launch uses `--config-file /dev/null codex-ui --managed=true` followed by the profile's transport and endpoint arguments. For private stdio the endpoint is the complete quoted bridge invocation. The manager passes this flag only to CodexUI. It is a command-line option and cannot be saved in a configuration file. Profile identity and the management socket remain separate from bridge selection.

The connection menu disables configuration changes in a managed window, even while disconnected. Reconnect uses the same profile. To choose another bridge, change the profile and restart its UI, or launch `codex-ui` independently.

### Run a private bridge

Select **Stdio · owned child** under **Bridge → CodexUI ↔ bridge**. Choose the bridge executable and its native configuration file. Use `/dev/null` for command-line configuration alone. The bridge runs in the foreground on the same host as CodexUI. Its configuration must leave every listening frontend disabled. You can independently select an owned stdio app-server, an existing Unix socket or an IPv4/IPv6 WebSocket provider under **App-server**.

Manager prepares any separately managed provider before it opens CodexUI. Its native `codex-ui-stdio remote --exec` option starts exactly one bridge. The window can appear while the provider is still starting or signed out. **Check readiness** contacts the existing window without launching a second bridge. Manager obtains provider state and account replies from that window over its user-only activation socket. No other frontend connects to the private pipes. Choose a listening bridge for CodexWUI, a separate observation controller or handover between independent clients.

### Command-line changes for private stdio

The installed XDG menu entry runs the Manager from the configured installation prefix with `--daemonize=false`. Manager opens its v2 registry. To use a separate registry, launch `codex-manager --profiles /absolute/path/profiles-v2.json --daemonize=false`. The registry selects the transport for each profile. Register the desired homes and tools in v2. Manager leaves the v1 registry untouched. Stop any previous owner before reusing a home.

| Program and section | Options and defaults | Private profile |
| --- | --- | --- |
| `codex-manager` | `--profiles` now defaults to `profiles-v2.json` in the CodexManager configuration directory | Select **Stdio · owned child** for the bridge and stdio for the provider. Manager constructs both commands. |
| `codex-ui-unix` and `codex-ui-stdio` | Unix enabled, stdio disabled | Pass `codex-ui-unix --disabled=true codex-ui-stdio --disabled=false`. |
| `codex-ui-stdio remote` | `--exec` empty, `--term-timeout 2`, `--kill-timeout 2` | Supply the bridge command as one argument. The two timeouts are the seconds before SIGTERM and then SIGKILL. |
| `codex-bridge` and `codex-bridge-stdio` | Unix enabled, stdio disabled | Run in the foreground with `--daemonize=false` and pass `codex-bridge --disabled=true codex-bridge-stdio --disabled=false`. Disable any additional configured listeners. |
| `codex-bridge-stdio local` | `--input-fd 0`, `--output-fd 1`, `--ownership take` | Keep the inherited descriptors for a private child. The alternative ownership value is `borrow`. |
| Bridge provider section `codex` | `--app-server-transport stdio`, `--app-server-executable codex`, `--codex-home` unset | Manager supplies the profile's executable and home for the owned provider. These settings control the second link. |

Both stdio instances have a `connection` section. Its defaults are `--read-timeout 0`, `--write-timeout 0`, `--read-block-size 16384`, `--write-block-size 16384`, `--maximum-write-queue-bytes 134217728`, `--write-queue-high-watermark 0`, `--write-queue-low-watermark 0` and `--terminate-timeout 1`.

See the [direct launch example](interaction-guide.md) for quoting. Inspect the installed options with `codex-manager --help=expanded`, `codex-ui codex-ui-stdio remote --help=exact` or `codex-bridge codex-bridge-stdio local --help=exact`. Substitute `connection` for `remote` or `local` to see the queue controls. Use `--config-file /dev/null -S` to inspect built-in values without loading personal settings.

## Migrate the listening probe

The default readiness executable is now `codex-controller`. Manager runs the selected executable with `codex-controller --json` and the selected `codex-controller-<transport>` instance. AISuite 4 removed the observation options. Remove saved event settings from the probe configuration. The monitor still releases control and performs explicitly requested account operations. A private window reports readiness itself.

In **Local tools**, review any saved readiness command that names `codex-bridge-client`. Choose the replacement deliberately. Custom executables remain as configured and must expose the current instance names in expanded help. In the selected native configuration replace the `codex-client` section with `codex-controller` and the `codex-bridge-client-` instance prefix with `codex-controller-`. Preserve file paths and connection values. Use **Check installed transports** and inspect the manual launch instructions. Version 1 files remain untouched and the active registry stays at version 2.

## Sign in and account status

![Profile sign-in dialog using a simulated device-code login](../media/codex-manager-authentication.png)

**Account / Sign in** shows the profile name, app-server host and exact `CODEX_HOME`. Start/connect the backend there if necessary, then choose one of these methods:

| Method | Local app-server | Remote app-server |
| --- | --- | --- |
| ChatGPT device code (default) | Open the verification page and enter the displayed code. | The same flow; the browser can run on the manager machine or another device. No callback tunnel is needed. |
| ChatGPT browser callback | Start sign-in and choose **Open browser**. | Copy the URL and open it on the app-server host, or arrange its localhost callback tunnel yourself. Device code avoids this requirement. |
| OpenAI API key | Enter the key in the masked field and choose **Sign in**. | The key is sent through the configured bridge to the remote app-server. Use a trusted, protected connection. |

The app-server performs and persists authentication. The manager does not copy auth files, export keys, or own OAuth refresh tokens. The key entry is cleared after submission. Login URLs and device codes stay in the active dialog/runtime and are not written to the manager's log or profile registry. External-token OAuth integrations that own and refresh tokens themselves are a separate app-server mode, not a manager credential store.

**Open browser**, **Copy URL**, **Copy code**, **Cancel sign-in**, **Refresh account** and confirmed **Sign out** are available in the dialog. Closing the dialog leaves its pending sign-in running; reopen it to continue or cancel. An unsuccessful or unsupported flow offers another method or the host-specific fallback commands. Device-code availability can depend on account/organization settings. Sign-out affects every client sharing that app-server home, not other independent homes.

With a private bridge, keep control in CodexUI. Manager sends account changes through that controller. If you have released control, choose **Claim control** in the window first.

With a listening bridge, the manager remains a bridge observer except while performing authentication. If CodexUI already owns control, choose **Release control** in CodexUI, perform authentication in the manager, then choose **Claim control** in CodexUI. Closing that UI window also releases its control. The manager never forcibly takes control, closes an active conversation, or changes the bridge's access policy.

Backend connection and account status are separate. A reported account means credentials are configured, not that quota, subscription access or inference has been verified. An explicit unauthorized inference notification displays **Authentication rejected**. Connection loss clears account certainty and active login details; reconnect and refresh to discover the authoritative outcome. No automatic login retry can switch accounts or replay an API key. Browser/device login completion is correlated by login ID, and request responses by connection-local request IDs. Other profiles retain independent runtimes and authentication state.

The implementation uses the app-server's existing [`account/read`, login, cancellation, logout and account notifications](https://learn.chatgpt.com/docs/app-server#authentication-modes) through the profile’s connected frontend. It does not start another app-server for login. Account requests have a bounded response wait; an interactive login has a ten-minute manager deadline followed by cancellation when its login ID is known. If the connection or a request times out before an outcome is known, refresh account state instead of assuming success or logout.

## Ownership and remote hosts

| Ownership | Behavior |
| --- | --- |
| Managed locally | Uses a stable per-profile systemd user service on this machine. |
| Managed over SSH | Uses that host's systemd user service through noninteractive, host-key-verified SSH. |
| Started externally | Displays foreground startup/shutdown commands and observes readiness; never stops the external process. |

For an app-server using stdio, the bridge owns its child app-server; the separate app-server ownership fields do not apply. For Unix providers, choose local, SSH or external ownership. Network app-servers must be started externally or explicitly managed over SSH, as required by the deployment policy. A Unix provider must share its host with the bridge. CodexUI cannot directly reach a remote Unix frontend; use a network frontend or configure a separately prepared tunnel as an external local endpoint.

A local bridge is manageable with every supported frontend transport. Bridge and app-server can run on different hosts and be managed independently over SSH. SSH authentication uses the configured alias, optional identity-file reference, agent and normal SSH configuration. Known host keys must already be verified; the manager never accepts unknown keys automatically. The remote account needs a working systemd user manager; for unattended services after logout, arrange its lifetime with the host administrator, for example through linger. The manager does not change host-wide service policy.

Lost SSH supervision means **status unknown**, even when a prior process was running. On reconnect the manager checks and adopts the same service instead of starting a second copy. Service description and identity are checked before adoption and shutdown. Do not edit or remove a profile while its owned processes are running or their status is unknown; restore supervision and stop them first.

## Lifetime and isolation

Owned units use `codexmanager-<profile-uuid>-{appserver,bridge,ui}.service`. Backend services persist independently of the manager or an SSH terminal. An owning launch holds a nonblocking lock in its effective `CODEX_HOME`, preventing two manager stores from launching that same managed environment. The launch uses `flock --no-fork` on the service that owns the home. This is the app-server for a managed listener, the standalone bridge for its stdio child, or CodexUI when both links use stdio. A separately managed app-server keeps its own lock when CodexUI owns the bridge. Configuration checks run without acquiring this lock. Registration validation rejects shared homes, duplicate Unix sockets and conflicting listener ports within the known profile inventory. Local home aliases are resolved when possible; distinct SSH aliases must consistently identify the same machine because the manager cannot prove that two arbitrary aliases refer to one host.

**Stop profile** stops only verified owned components in reverse dependency order. Systemd first sends its normal termination signal and escalates after the configured 15-second stop timeout. External components remain running. Closing CodexUI stops its stdio bridge and any app-server owned by that bridge. A listening bridge and any independently started app-server keep running. Closing the manager window hides it to the tray, or minimizes it when a tray is unavailable. **Quit manager** leaves services and UI windows running. **Remove registration** never deletes a home, authentication or conversation history. To restart, stop the profile, then start it again.

Distinct homes separate Codex state; they are not filesystem security boundaries. Network access controls and TLS remain deployment responsibilities. Environment overrides support non-secret `KEY=value` entries. `CODEX_HOME` and UI identity variables come from the profile; secret-like variable names are rejected. Keep secret values in appropriate host-side credential stores. Known bearer/API token forms are redacted in displayed/exported service logs; arbitrary process output cannot be guaranteed secret-free.

## Storage and diagnostics

Version 2 profiles use Qt's `AppConfigLocation` for **CodexManager**, normally `~/.config/CodexManager/profiles-v2.json`. The previous `profiles.json` stays untouched. Version 1 files cannot be imported or opened for writing. Register existing homes explicitly to use them in version 2. Writes are atomic and owner-readable/writable; an invalid store is never silently replaced. Import/export copies configuration references, not home contents or credentials. `codex-manager --profiles /absolute/path/profiles-v2.json` selects a different registry. A lock prevents two managers from writing the same registry concurrently.

Each profile stores the Codex portion of the deployment under `deployment`. It includes `bridge`, `app-server` and, for listening deployments, the `controller` client command and configuration. This section uses the corresponding component definitions from the deployment schema. A complete MQTTMCP bootstrap document has additional required components and is outside the profile import format. The Manager stores supervision, SSH, TLS file paths, bind overrides, display preferences and any additional browser listener alongside this section. The optional listener uses the same WebSocket choices as the primary bridge.

The native and web editors share the [embedded transport choices and defaults](../../src/manager/DeploymentDefaults.json). The [maintainer projection](../../cmake/manager-defaults.jq) derives them from the canonical schema. To refresh after a schema change, run the following from the CodexUI source root with `SCHEMA` pointing to MQTTMCP's `deployment.schema.json`.

```sh
jq -f cmake/manager-defaults.jq "$SCHEMA" > src/manager/DeploymentDefaults.json
```

Review the generated difference and rebuild. Ordinary builds and installed programs need neither jq nor an MQTTMCP checkout.

Use `codex-manager --config-file /dev/null -S` to inspect native SNode.C configuration and metadata with the built-in defaults. Use `codex-manager --config-file /dev/null manager-web local -S` to inspect the HTTP listener’s local address options. To generate a native configuration file, select a new output path with `--write-config=/path/to/manager.conf`. These operations leave the profile registry unopened and skip service supervision. The native configuration file and the profile registry have separate purposes.

Details contains **Overview**, **Configuration**, **Setup & startup**, and **Logs** tabs. Technical paths can be expanded. Logs support refresh from local/remote journals, filtering, paused updates, copy and export. The log buffer and helper-command output are bounded. Process running, connection state and protocol readiness are displayed separately; no conversation or inference counts are synthesized.

## Development qualification

The `codexmanager` CTest entry exercises profile storage, deployment commands, quoting, conflicts, independent service lifecycles, SSH loss/adoption, ownership refusal, failed/cancelled startup, native window identity/activation, installed bridge/client/UI command parsing, and actual manager widgets. Service/SSH fixtures are explicitly simulated. Its installed-configuration checks require AISuite's bridge/client executables on `PATH`; TLS fixture files validate option parsing only, not a TLS handshake.

Run through Xvfb with the offscreen Qt plugin. Repeat geometry cases at DPR 1.0, 1.25, 1.5 and 2.0. `CODEXMANAGER_EVIDENCE_DIR` selects a screenshot directory. The separate `liveLocalProfiles` test requires `CODEXMANAGER_LIVE_QUALIFICATION=1`; it creates disposable homes and uniquely named real systemd services, starts the actual bridge/app-server/UI for stdio and Unix providers, checks both windows' activation sockets, stops one while the other remains ready, and cleans up owned services. Run it explicitly against the rebuilt `codex-ui`; it does not authenticate or request inference. Live remote hosts, TLS handshakes and Bluetooth hardware need separate environment-specific qualification.

## Delete a profile

The profile card's action menu offers **Remove from manager…** (registration only) and **Delete profile and its data…** (permanent cleanup). The latter previews the exact home host/path and local manager-settings directory, checks ownership, requires an exclusive-use confirmation and the exact profile name, stops verified managed components, deletes the two directories, and removes the registration last. Closing the dialog after confirmation does not cancel cleanup; its progress remains on the card. Keep the manager running until cleanup completes. Failed cleanup retains the registration and explains that some files may already have been removed; resolve the error and retry.

New local homes created by the manager contain `.codexmanager-owner` with their profile UUID. Existing generated `.codex-<first-eight-UUID-characters>` homes are recognized as legacy homes, subject to explicit exclusive-use confirmation. Other pre-existing homes are registration-only by default. To opt a dedicated existing home into deletion, first establish that no other profile or application uses it, then create a regular, owner-only `.codexmanager-owner` file containing the exact profile UUID shown in its exported configuration. Do not mark a shared directory. The default `~/.codex`, your home directory and its ancestors remain protected even with a marker.

Full cleanup requires Python 3.11 or newer with safe directory-relative deletion and Linux `/proc` on the target host. It rejects symlinked target paths, overlapping registered homes, mounted subtrees, mismatched ownership, a held runtime lock, and visible same-user Codex/app-server processes using the home. Symlinks inside a deleted tree are removed without following their targets, preserving linked shared instructions. Keep SSH aliases consistent and confirm exclusive use across other registries and machines: the manager cannot prove that two different SSH aliases identify the same host. Unmanaged components must be stopped by their owner before deletion.

SSH profiles use the same guarded cleanup on their configured host. With no SSH target, the **Manual instructions** tab provides the exact commands to run on the actual app-server host and this machine; every command independently previews and confirms its target. Remove the registration after those commands succeed. The manager does not guess that an externally hosted home is local.

Deletion removes credentials stored inside the home, not OpenAI authorization grants or credentials in an external OS keyring. Use **Account / Sign in… → Sign out** first if that is also wanted. Source checkouts, external data reached through symlinks, socket locations, and system journals are outside the deletion scope. A failed partial deletion leaves an ownership marker for retry; local startup refuses a home marked as partially deleted.

## Browser access from the Qt manager

CodexManager remains one Qt application. Its main thread owns the profile registry and runtime objects; one SNode.C event-loop thread serves the manager web interface using Express. Both interfaces use the same configuration, validation and process ownership. Closing the Qt window leaves web access available; quitting the application closes web access and leaves backend services running as before. This is not a headless deployment.

Open **Manager menu → Web interface settings…** to enable HTTP or HTTPS, choose their bind addresses and ports, set the authentication username and password-file path, and select HTTPS certificate/private-key paths. The configuration-file field shows the destination used by Save. The dialog reads and writes SNode.C options; it does not store listener settings in Qt preferences. Building this feature requires SNode.C's per-option `promoteDefault()` and public `utils::Config::writeConfig()` APIs.

Save persists changes for the next manager startup; it does not reopen listeners or replace the current authentication middleware. **Currently running** shows actual listener status and browser URLs, with buttons to open active interfaces. Restart CodexManager after saving to activate changes. Explicit command-line arguments still take precedence after restart. With multiple configuration files, saving targets the first file in SNode.C's effective configuration-file list; the dialog displays that path before saving. A disabled configuration source such as `/dev/null` is not a persistence destination.

Both manager web listeners are disabled by default. To enable local access, create a regular file owned by your user, readable only by that user, containing a password on its first line. Keep this file separate from exported profile definitions. Then run:

```sh
codex-manager --manager-web-password-file /absolute/path/manager-password \
  manager-web --disabled=false local --host 127.0.0.1 --port 4510
```

Open `http://127.0.0.1:4510/` and authenticate as `manager` using that password. `--manager-web-user` changes the username. Installation provides the static manager assets under `<prefix>/share/codexui/manager-web`; development builds can select the source assets with `--manager-web-root /absolute/path/CodexUI/src/manager/web`. Listener settings use SNode.C configuration and help, including IPv4 bind addresses, ports and TLS. The Qt application must remain in the foreground; daemonization is rejected.

For direct access from another machine, configure the `manager-web-tls` listener with a trusted server certificate and restrict network access to authorized users:

```sh
codex-manager --manager-web-password-file /absolute/path/manager-password \
  manager-web-tls --disabled=false \
    tls --cert /absolute/path/server-chain.pem --cert-key /absolute/path/server.key \
    local --host PRIVATE_INTERFACE_ADDRESS --port 4511
```

Alternatively, put the loopback HTTP listener behind an authenticated TLS boundary that preserves the public Host header, `/api` routes and the SSE event stream. HTTP Basic credentials must not cross an untrusted plaintext connection. The manager page, API, events and assets share the same authentication boundary. State-changing API calls require a same-origin request with the `X-CodexManager-Request: 1` header. API keys entered for profile sign-in are sent to that profile's app-server and are never saved in the manager registry.

The browser interface offers profile creation/configuration, import/export, backend startup/shutdown, account operations, logs, registration removal and guarded data deletion. A native-app action explicitly opens CodexUI on the manager's desktop. Edits carry the registry revision, so a stale form cannot overwrite another interface's changes. Accepted operations outlive a browser connection; after a connection error, inspect the current state before retrying a mutation.

### Open a particular profile in CodexWUI

For a listening bridge with a WebSocket endpoint, the profile card offers **Start & open CodexWUI** or **Open CodexWUI**. A private profile supports **Open native app on manager desktop** and has no CodexWUI endpoint. The manager opens the profile's bridge page after protocol readiness, and that page connects directly to its own bridge. The manager is not a conversation proxy.

For an existing WebSocket/WSS frontend, leave **Additional browser listener** disabled. For a Unix, raw stream or Bluetooth native connection, configure an additional WebSocket/WSS listener on the same bridge with a distinct endpoint. Both listeners share the profile's existing app-server and exact `CODEX_HOME`; keep their WebSocket paths identical. All configured component listeners participate in collision checks.

The browser connect hostname must be reachable from the browser's machine. A listener bind address such as `0.0.0.0`, an SSH alias or server-local `localhost` does not provide that reachability. **Browser address** optionally supplies the externally reachable HTTP(S) page address, including a reverse-proxy directory prefix ending in `/`. The bridge endpoint is derived beneath that directory. Protect the bridge's page and WebSocket endpoint separately; manager authentication does not authorize another port automatically.

Manager links include an explicit same-origin `bridge` query parameter. CodexWUI built from this revision uses it ahead of a previously saved endpoint, including for custom WebSocket paths. Rebuild and deploy the CodexWUI artifact alongside this feature; an older artifact does not implement that navigation contract.

### Verification

The shared-controller tests exercise Qt/browser-visible inventory changes, stale revisions, runtime ownership, browser listener launch arguments, URL generation and guarded deletion. When Node and Chrome are available, `codexmanager-web` launches the actual Qt manager and SNode.C listener with disposable profiles and simulated service/bridge helpers. It exercises authenticated HTTP/HTTPS, origin rejection, browser form submission, SSE updates, direct profile navigation, account controls, deletion, concurrent requests and process shutdown. Its HTTPS test uses a disposable self-signed certificate; it does not qualify a deployed certificate chain or remote host. Run these tests through Xvfb with the offscreen Qt platform, as required for native qualification.
