<!-- snodec:begin page-header -->
<a id="banner"></a><a id="page-overview"></a>
<p><picture><source media="(max-width: 640px)" srcset="../media/nav/banner-guides-compact.svg"><img src="../media/nav/banner-guides.svg" alt="CodexUI — Guides" width="100%"></picture></p>
<p><a href="README.md#banner" title="Up to Guides"><picture><source media="(prefers-color-scheme: dark)" srcset="../media/nav/up-guides-dark.svg"><img src="../media/nav/up-guides-light.svg" alt="Up to Guides" title="Up to Guides" width="160" height="28"></picture></a><a href="https://github.com/VolkerChristian#banner" title="Volker Christian account"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="../media/nav/account-icon-dark.svg"><source media="(max-width: 640px)" srcset="../media/nav/account-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="../media/nav/account-dark.svg"><img align="right" src="../media/nav/account-light.svg" alt="Volker Christian account" title="Volker Christian account"></picture></a><a href="https://github.com/SNodeC#banner" title="SNode.C organization"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="../media/nav/organization-icon-dark.svg"><source media="(max-width: 640px)" srcset="../media/nav/organization-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="../media/nav/organization-dark.svg"><img align="right" src="../media/nav/organization-light.svg" alt="SNode.C organization" title="SNode.C organization"></picture></a><a href="../../README.md#banner" title="CodexUI repository"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="../media/nav/repository-icon-dark.svg"><source media="(max-width: 640px)" srcset="../media/nav/repository-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="../media/nav/repository-dark.svg"><img align="right" src="../media/nav/repository-light.svg" alt="CodexUI repository" title="CodexUI repository"></picture></a><br clear="all"></p>
<!-- snodec:end page-header -->

# Interaction guide

## Using CodexUI

Start with the [native or browser first run](../../README.md#first-run). This page explains user behavior first, then records the native interaction/presentation contract. AISuite and the app-server own protocol, conversations, tools and persistence; CodexUI owns local presentation and interaction.

- **Connect and claim control:** use [Connection and controller ownership](#connection-and-controller-ownership). Controller/observer roles are not authentication; only connect trusted peers.
- **Send and navigate:** select a thread, type a prompt and press Enter; Shift+Enter inserts a newline. Pending input stays associated with its destination when switching threads. See [Prompt submission and acknowledgment](#prompt-submission-and-acknowledgment) for the full keyboard/queue behavior.
- **Attach files or pasted images:** use the file picker, Paste or drag/drop (up to sixteen attachments). File paths must be accessible to the app-server; selecting a local file does not upload it to a remote host. Pasted PNGs persist without automatic expiry, including unused pastes. Protect and manage the application's attachment directory deliberately.
- **Read long conversations:** scrolling away from the bottom pauses follow-tail; return to the bottom to resume. Load 80 reveals more retained activity without replacing the conversation. See [Conversation scrolling](#conversation-scrolling).
- **Inspect changes and activity:** use Plan, Agents, Changes and the per-thread inspectors; visibility switches hide presentation, not provider history. See [Inspector and Info presentation](#inspector-and-info-presentation).

- **Receive external data** through [External MQTT observations](#external-mqtt-observations) with an explicit controller grant.

## Known limitations

- Approval dialogs check bounded transport shape and reject unsafe context. Standard MCP form responses are validated against their requested schemas; unconstrained `openai/form` requests retain their JSON editor, and file-change stale-revision gating remains outside this dialog. Agent approval/sandbox policy remains separate; see the [approval boundary record](../architecture/remediation/findings-ledger/findings-and-crosswalk.md#unresolved-evidence-questions-and-approval-gates).
- Native interactive qualification remains incomplete, not an approval of every UI path. The [qualification record](../qualification/native-results-2026-09-27.md#banner) records its environment and outstanding work.
- Dense emoji-heavy diffs were slow with the recorded stock Qt 6.10.2 build. An isolated patched-Qt experiment is not an installed fix or a promise for other Qt versions; the [performance record](../qualification/native-results-2026-09-27.md#banner) owns those measurements.
- Browser scope differs from native scope. Consult the [native-only 1.0 features](../web/contract-1.0.md#native-only-in-10) rather than assuming parity.

## Detailed native presentation contract

The [method-level internal API](../architecture/ui-internal-api.md#banner) owns the native logic/UI boundary. The specifications below describe the projection and interaction rules, not a prerequisite for first use. All Qt popup/context menus, including text-widget menus, use a compact white rounded surface, neutral border, 30-pixel actions, neutral hover, blue-tinted checked actions, muted disabled actions and inset separators.

## Conversation source and structure

One shared `NodeGraph` is the sole current native representation of app-server
state. The SNode.C worker writes it and Qt performs short non-blocking reads of
the selected thread's nodes. Cards and inspectors pin only current immutable
node storage needed for a render pass; they do not retain another domain or
view model. Qt keeps only renderer mechanics such as scroll anchors, folding,
expansion, focus, geometry, and the editable composer form.

Conversation history is retained canonically in NodeGraph. The established
view receives only the current 80-activity window (plus pinned owning prompts)
and commits that complete value window in one reconciliation. Only rows in the
viewport and bounded overscan own a `ConversationCard`; a thread replacement
prepares just that first resident surface invisibly before its atomic reveal.
Clicking Load 80 expands model data and cached scalar heights while preserving
the same bounded residency. A card leaving residency saves compatible semantic
interaction state and its scalar height, then releases its widget; returning
constructs the same sole renderer without moving pixels or changing semantic
state. Thread rows materialize for the currently expanded hierarchy. Inspector
row widgets are constructed only for the active tab when that tab's effective
snapshot changes. Every graph read ends before a QWidget is called, and no
permanent parallel domain model or NodeId-to-widget registry exists.

The conversation has one semantic grouping level: an app-server turn contains
its items in server order. When a turn has a prompt, its first You card is the
structural Turn root; `ConversationView` paints the continuous cross-row Turn
decoration while each resident row remains one sibling `ConversationCard`.
Steering You cards are nested with the activity they steer rather than starting
a second visual turn. For every turn represented in the retained activity
window, the graph-backed projection identifies that opening prompt from the
complete turn and pins its model row outside the activity budget. History
paging therefore never promotes a later steering You card to turn ownership;
loading earlier activity retains the same root identity without duplication.
Authoritative cards are keyed by stable thread, turn, and item IDs; local
prompt cards are keyed by their submission IDs. The same keyed reconcile path
handles initial display and updates, mutating a resident card in place and
updating only model/scalar state while it is offscreen. An identical visible
node state does not rebuild widgets or change geometry.
The complete prompt content, including attachments, adds the canonical 8 px
structural section gap before its first nested turn card. This spacing is
layout geometry and never becomes part of authored Markdown.

Sending a new-turn or steering prompt resumes bottom following so the submitted prompt becomes visible, including after reading earlier messages. Rejected submission preserves the draft and reading position. Composer focus remains in place.

Mouse-wheel and touchpad gestures retain Qt's native platform/device data.
`MiddleRegionWidget` selects one phased owner across nested conversation and
composer scroll surfaces, preserves that owner across pointer crossing and
boundaries until ScrollEnd, and separately records whether the conversation
follows the bottom or is manually paused.

Expanded native project cards start with up to eight content rows and scroll independently. Drag the small horizontal grip in the gap below a project to resize its body: upward shrinks that project and shifts all following cards upward; downward grows it and shifts following cards downward. Their heights stay unchanged. The range runs from one complete content row to the loaded expanded content. With the project heading focused, Alt+Up/Down adjusts its height by one row; accessibility exposes the same increase/decrease actions. The chosen height is saved per project and server alongside expansion state and survives refresh, collapse/expand, scrolling and application restart. Smaller loaded content temporarily reduces the displayed height; loading more content restores the saved limit.

## Thread identity and prompt routing

- The selected thread is identified by its stable app-server thread ID.
- The Conversation heading reports `Last activity` from one monotonic
  effective activity timestamp. After hydration it starts at the greater of the
  app-server's `updatedAt` and optional `recencyAt`. During the live session,
  meaningful thread-scoped protocol traffic in either direction advances it
  immediately. Selection-driven `thread/read` and `thread/resume` hydration,
  global connection traffic, and catalog traffic do not count as activity.
  Live traffic does not alter thread ordering. A local prompt that starts a
  turn owns a separate client-local turn-order value; it is not persisted by
  CodexUI and never rewrites provider `updatedAt` or `recencyAt`.
- The visible sidebar order contains confirmed root threads only. Minimal
  thread placeholders created by scoped protocol traffic remain retained but
  invisible until an explicit list, read, resume, create, or fork admits them
  as roots. A valued `parentThreadId` immediately assigns structural child
  ownership, so child threads never flash in the root list while later agent
  correlation is pending.
- The sidebar sort control exposes exactly `Alphanumeric`, `Created`, and
  `Recent`; `Recent` is the default. `Alphanumeric` compares displayed titles
  case-insensitively with natural-number ordering (2 before 10) and places
  number-leading titles first. `Created` uses app-server `createdAt`, newest
  first. `Recent` orders root thread groups by the start/admission of their
  newest turn, newest first. Missing timestamps sort last and canonical IDs
  break exact ties. The directions are fixed; there is no separate direction
  control.
- `createdAt` and `recencyAt` first become available to CodexUI when an
  app-server thread descriptor from `thread/list`, `thread/read`,
  `thread/start`, `thread/fork`, or a thread notification contains them. The
  app server advances `recencyAt` when a turn starts. `updatedAt` instead
  describes stored thread changes; it is still retained for activity display
  but deliberately has no `Last changed` sort option.
- Thread discovery explicitly asks for `recency_at`, descending, with a
  bounded page size. Startup first requests one DB-only page and paints it
  immediately. CodexUI then requests the same first page with app-server file
  reconciliation enabled in the background; that scan repairs missing or
  stale database metadata and replaces the authoritative paging cursor without
  blocking initial presentation. There is no manual Repair action. Near the
  end of the visible list, each scroll threshold follows one repaired
  `nextCursor` page at a time. Thus the catalog becomes complete on demand
  without making every startup wait for every persisted thread file.
- Admitting a prompt that starts a turn immediately assigns a monotonic local
  turn-order value, re-sorts `Recent`, and promotes its root thread group. The `turn/start`
  response does not carry a refreshed thread `recencyAt`, so successful
  acknowledgement re-evaluates the list and confirms that local value without
  a visible jump. Definitive rejection removes it and restores the previous
  order. `Created` and `Alphanumeric` re-sort only when their own keys change.
  Steering an already active turn does not change turn order. Stale provider
  timestamps cannot undo a confirmed local turn order, and unrelated traffic
  never changes it.
- The Plan inspector preserves app-server step states while the owning turn is
  active. If a stale step still reports `inProgress` after its owning turn or
  thread becomes terminal, the display reconciles that step to `completed`,
  Failed, or Interrupted. Pending steps remain Pending, and retained protocol
  data is not rewritten.
- Each visible thread is presented as a compact card. Its status indicator is
  part of that card, and hover and selection strengthen the same card surface
  instead of introducing a separate row treatment. The Sort and Transport
  controls share the compact centered-chevron treatment. Hover details expose
  the effective `Recent turn`, provider `Created`, and synthetic `Last
  activity` times; missing provider values are reported as Unknown.
- Status circles use vivid blue for a thread that is running, vivid purple for a running descendant, red for a failed result not yet inspected, vivid pink (`#ec4899`) for another finished result not yet inspected in the thread or a descendant, green for loaded, and gray for not loaded. Running states take precedence over result attention, and unseen failures take precedence over unseen successful results. Opening a thread preserves pending inspection. Clicking, scrolling, or typing inside its conversation or composer clears its own pending inspection only while the completed turn’s final-answer content is visible, or the last content card of a failed turn is visible. Failed turns do not require a final-answer card. Acknowledgment clears red or pink without changing the recorded outcome; other unseen descendant results keep their displayed ancestors, sections, and projects indicated. Archived or search-filtered descendants do not contribute result attention until the filter includes them, and children placed in another group contribute attention there. Collapsing a displayed hierarchy preserves its attention. Completion in the open conversation also awaits this interaction; focus, activation, pointer movement, and programmatic scrolling do not acknowledge it. Historical results do not create attention, and duplicate completion notifications do not recreate it after inspection. Inspection state lasts for the current client session.
- A left click selects a thread and changes the displayed conversation. A
  right click opens actions for the pointed-to card without changing the
  selected thread or displayed conversation. That card retains its hover
  treatment until the non-blocking menu closes; dismissing the menu does not
  replay the closing click into another control.
- The opening card of a turn has a **⋯** menu beside Copy. The first actions are **Quick fork from here** and **Fork from here with options…**, followed by a divider and **Remove this turn and all later turns…**. Both fork actions include the selected turn and earlier history, preserve the source, and reuse the thread fork defaults and options dialog. To remove history, choose **Remove this turn and all later turns…**, review the confirmation, and choose **Remove turns** to permanently remove that history. Earlier turns remain; file changes and commands already performed are not undone. This requires an idle, persistent thread with paginated history and controller access, with no pending prompts or conflicting thread operations. The menu belongs to the complete turn, including turns without a user message; steering messages do not repeat it.
- Sending always targets the visibly selected thread. CodexUI validates the
  visible selection before dispatch and never creates a thread as an implicit
  fallback for missing or inconsistent selection state.
- A new thread is created only from an explicit New Thread intent. Its dialog captures the workspace, optional name, instructions, and ephemeral state. Workspace paths are entered in the app-server filesystem context in both frontends. An unambiguous project root is inherited; multiple roots and standalone threads require an explicit choice. The inherited path can be overridden before creation. New thread, Fork with options and Change workspace offer the target project’s app-server roots alongside manual entry. Project root editing retains multiline text and offers Add root through the same selection dialog. Workspace selection browses only the app-server filesystem (local to the app-server host), with no This computer option or source switch. Native and browser attachments use the same selection view for This computer and App-server. Local files are uploaded to the displayed app-server directory before attachment admission, while server files retain their server paths. Browser local browsing requires HTTPS or localhost, browser directory-access support and an explicit directory grant; the application then lists that granted directory in its shared selection view. A long upload destination remains available in the browser status tooltip. Cancelling or failing an upload admits no partial attachment batch; copies already written on the server remain there. Sections currently have no workspace-default field.
- File selection lists folders first and distinguishes file types with icons. The native dialog uses the configured desktop icon theme and Qt’s platform single/double-click activation behavior. The browser uses application icons and a saved **Item activation** preference. Both sources share the same view, with a **..** parent entry, Up navigation, keyboard selection and a context menu for opening, refreshing, showing hidden files and copying paths. Browser navigation stays within the directory permission granted by the user for local files.
- An existing thread's confirmed workspace appears beside its title. Change workspace shows one editable path prefilled with that workspace, without a duplicate read-only current-path field. Click the path or choose **Change workspace…** from that thread's context menu, including for an unselected thread. An unloaded target is resumed through a metadata-only request without selecting it or loading history. The action is unavailable during an active turn or without controller access. A pending request retains the confirmed path until app-server reports the change; failure leaves that path and composer drafts intact. Long paths are elided, with the full path in the tooltip, accessibility description and Copy action. Project or section reassignment does not change workspace.
- Workspace is not an upcoming-turn setting. The second settings row starts with **Collaboration mode**, followed by Approval, Style and Additional. Collaboration mode is no longer in More; an unreported value remains distinct from Code mode. Unsent setting edits remain memory-only across thread switches.
- `thread/start` does not accept the chosen display name, so creation retains
  that name as a local overlay while the draft ID is replaced by the
  authoritative thread ID, then sends `thread/name/set`. Blank, stale, or
  mismatched provider payloads never expose the ID as the title. The overlay
  retires only when the matching name acknowledgement arrives.
- The **Assign project** and **Assign section** menus put **New project…** and **New section…** first, followed by a divider and the existing choices. Creation uses the existing form and assigns the context thread only after the app-server returns the new group ID. Cancelling sends nothing. Creation failure preserves the current membership; assignment failure is reported while the successfully created group remains available. Sections remain shared across projects.
- The thread menu exposes `Quick fork` and `Fork with options…`. Quick fork inherits the source context. Fork with options opens the same workspace, name, base-instructions, developer-instructions, and temporary-thread fields as New thread; the generated name is editable. Both modes inherit the source project and section captured when the fork is submitted, including an unassigned project or section. Changing the workspace does not change that membership. Membership assignments are persisted through the app-server; a failed assignment is reported while the created fork remains usable.
- Automatic fork names preserve lineage and choose the first unused direct
  child number. Repeated forks of `Original` become `Original (fork 1)`,
  `Original (fork 2)`, and so on. Forking `Original (fork 1)` produces
  `Original (fork 1.1)`; further nesting appends another component.
- `thread/fork` accepts the context overrides but no name. After it returns,
  CodexUI applies the chosen fork name as a local overlay before the new row is
  presented and sends that name through `thread/name/set`. Mismatched or stale
  provider names cannot replace the chosen display name; the matching name
  acknowledgement retires the overlay.
- Background thread activity, list refreshes, reconnects, and creation by
  another frontend never change the user's selected thread. Completion of a
  locally started creation likewise selects the returned thread only while
  its optimistic draft remains visibly selected; later navigation is
  preserved while the draft's queued prompts continue independently.
- A successful `thread/fork` result is already a loaded, event-subscribed
  thread. CodexUI selects it without inserting a redundant `thread/read` or
  `thread/resume` gate, so its first prompt can proceed directly to
  `turn/start`.
- Selecting a thread hydrates it once per bridge connection even when the
  discovery result already contains an active turn. The full read is merged
  into the thread's current graph nodes, so live Plan and Agents state
  cannot be erased by an incomplete reconstruction. Reload remains the
  explicit forced fresh-read action.

## Prompt submission and acknowledgment

With the prompt editor focused, Enter (including keypad Enter) submits through
the same admission path as the Send button. Shift+Enter always inserts a new
line, including when Control or Meta is also held; Control+Enter and Meta+Enter
remain submission aliases, while Alt+Enter does not submit. Auto-repeated Enter
events and Enter used to confirm an active input-method composition never
submit a prompt. Auto-repeat is consumed instead of inserting an accidental
newline. Send and Steer are enabled only when admission is available and the
draft contains non-whitespace text. Focus uses the canonical blue composer
border without changing its geometry. Submission retains the editor's exact
logical text, including leading and trailing whitespace and every internal
blank line; whitespace-only drafts remain inadmissible. Platform-native CRLF
or CR editor input is represented canonically as LF logical line breaks.

Submitting a prompt creates a client-local pending prompt card at the bottom of
the destination thread immediately. The card begins with the calm blue
user-card treatment and an emphasized border. If its authoritative app-server
user item has not materialized after one second, a brighter blue highlight
begins sweeping left and right.
Ordinary attached files appear as local Markdown links at the bottom of that
card from its first frame. The same composed Markdown is sent to app-server and
retained by the authoritative user message, so acknowledgment does not reflow
the attachment presentation. Filename URL delimiters such as `#` and `?` are
encoded as path content rather than being misread as a fragment or query.

Each pending prompt has a process-wide client-local submission ID and remains associated with its destination thread, including when switching away and back. A correlated successful `turn/start` or `turn/steer` result acknowledges request dispatch but does not by itself end waiting feedback. The original fixed one-second admission deadline remains in effect until the authoritative user item is materialized; definitive failure stops the sweep and retains an error/recovery card. Unrelated worker updates cannot start, stop or restart it.

The destination thread card follows the same awaiting-conversation state. Multiple pending prompts keep it active until none is awaiting dispatch or authoritative materialization. Request acceptance and conversation visibility are distinct; unrelated thread/catalog traffic cannot complete either lifecycle.

The timer controls only whether pending feedback is visible; it never
acknowledges or promotes the prompt. If the authoritative app-server item
arrives before or after the result, it inherits the pending card's stable visual
anchor and replaces it as soon as both correlation and acknowledgment are
complete. Only the correlated
`turn/start` or `turn/steer` completion callback acknowledges a prompt;
conversation events never infer acknowledgment. Each operation carries a
unique `clientUserMessageId`, which binds the authoritative user item without
confusing identical prompt text. A failed submission remains visible with an
explicit error state.

A prompt that starts a turn is the outer soft-blue turn card. A prompt admitted
through `turn/steer` appears immediately inside the active turn as a calm teal
`You` card with a right-aligned `steering` specialization. It uses the same
one-second delayed-feedback rule as the outer card. After
acknowledgment, the same stable row becomes a soft-teal inset steering card with
the canonical teal border and title treatment.
No optimistic card is exchanged for a second identity, and the turn grows
around it without changing existing nested card or local interaction state.

At authoritative materialization, the retained outer You card uses the canonical running presentation in place, without changing its stable visual identity. A successful request result can arrive first; during that accepted-but-not-entered interval the prompt remains waiting. Completion restores the canonical completed presentation without a geometry change.

The composer is cleared immediately after local admission and remains enabled.
Users may enter additional prompts while earlier prompts await acknowledgment.
Unsubmitted composer text and attachments form one shared local draft: ordinary
thread navigation retains them, and submission sends them to the thread that is
visibly selected at that moment. Explicit new-thread creation still starts with
a deliberately cleared composer.

The native prompt editor accepts clipboard images and local files through Paste
or drag/drop. These inputs share the file picker's validation, duplicate handling,
and sixteen-attachment limit. Drops copy references, never move source files;
ordinary text and web links remain text. Directories and unreadable files are
rejected, and an invalid batch leaves the existing attachment list unchanged.
Attachment-only prompts are allowed. Images/audio use the existing local-image/
local-audio protocol inputs; other files use the existing file-link representation.
This does not upload files to remote servers: paths must be accessible to app-server.

Attachment preparation runs serially off the GUI thread, preserving input order.
Send and the file picker wait for pending preparations while text editing remains
available. Clearing/replacing the draft invalidates pending results. The composer
joins its owned preparation pool before destruction; the pool never reads NodeGraph.
Pasted pixels become private PNG files under the platform's CodexUI application-data
directory (`attachments/`). They survive draft clearing, acknowledgement and process
exit so queued/recovered prompts and retained history do not reference deleted files.
These durable files currently have no automatic expiry, including unused pasted images.

Accepting New Thread immediately inserts one selected orange animated row in
the thread list. It represents a client-local draft row, not an app-server
thread. Sending the first prompt promotes the same row to the ID returned by
`thread/start`; animation continues until that prompt's `turn/start` callback
succeeds, then the same row adopts canonical styling. Creation or first-prompt
failure stops animation and leaves the row visibly failed. No duplicate row or
replacement transition is permitted.
Selecting an existing provider thread abandons an empty, unsubmitted local
draft and removes its optimistic row. After the first prompt has been admitted,
New Thread is visibly refused until that exact creation resolves; the existing
row, correlation, and authored input are never replaced by a second creation.
CodexUI queues submissions per thread and dispatches them in order: only one
unacknowledged prompt operation is in flight for a thread. After each result,
the next queued prompt is sent using the app-server state produced by the
preceding acknowledgment. Different threads remain independent.

Submission waits until the destination thread has completed its connection-
generation hydration. A provider-marked `notLoaded` thread is resumed before
the turn operation. If hydration fails before admission, submission is rejected
without clearing the composer draft; Reload must succeed before that prompt can
be admitted.

An admitted prompt is never submitted again automatically. In particular, a
thread-not-found result, disconnect, thread deletion, or provider-generation
reset cannot trigger a resume-and-resend path for `turn/start` or `turn/steer`.
If deletion or a provider reset invalidates the destination while work is
queued or in flight, the local prompt is detached from the invalid thread and
retained in explicit recovery state with its exact admitted text and attachment
links. The recovery card distinguishes definite failure from an outcome that
may already have reached the provider. Reconnection and hydration do not send
it; recovery requires a deliberate user action. Restoring a recovery card
never overwrites non-empty composer text or attachments: the current draft
remains intact until the user sends or clears it. Other app-server operation
failures remain terminal. An active resume prevents a concurrent hydration
read or turn operation for the same thread.

For an explicit new-thread draft, prompts entered while `thread/start` is in
flight remain attached to that draft. When creation succeeds, all pending
prompts move to the returned stable thread ID and are dispatched in order.

Authoritative user-message text is rendered as Markdown through the same safe
`MarkdownNoHTML` path as agent messages. Every authored logical newline remains
a visible line break in both a normal and steering You card, including the
empty visual row created by two consecutive newlines. Paragraph structure,
fenced code, and the exact retained Markdown source remain unchanged. The
locally admitted transitional card uses the same line-preserving projection,
so acknowledgement does not change its line layout.

Generated-image items show the app-server-saved image as a bounded thumbnail.
Selecting it opens the shared non-modal image viewer; encoded image data is
never displayed as generic activity text.
Multiple message attachments retain source order in one horizontal ribbon.
The ribbon never wraps or grows the card beyond its available width; horizontal
overflow appears only when required, while its vertical size remains bounded by
the tallest thumbnail. A standard 1 px neutral border, 6 px radius, 4 px inner
padding, and canonical dark surface enclose both thumbnails and scrollbar.
Thumbnails are vertically centered so each has equal top and bottom clearance. The
ribbon remains subordinate content of its existing card, never a nested card.
Available thumbnails are named keyboard targets and open on mouse release
inside the thumbnail or with Enter or Space;
unavailable placeholders remain announced but are not focusable. Markdown
links in Conversation and Inspector content are reachable by keyboard.

User messages use the canonical soft-blue identity surface. Final Codex
messages use the canonical soft-violet identity surface, while interim Codex
updates use the canonical soft-amber identity surface and identify their
phase in the header. Process cards
also remain neutral so they support rather than dominate the primary exchange.
Their lifecycle status is a normal-weight lowercase value at the right of the
header, immediately before Copy, and uses canonical semantic state colors.
An `imageView` item is completed once it materializes; generated-image and
fallback activity cards retain any lifecycle state supplied by the app-server.
Thread rows, conversation metadata, Inspector entries, and process cards share
the same vocabulary: `running`, `completed`, `failed`, `interrupted`, `pending`,
and `not loaded`. Command exit
code, cwd, and duration; file totals; and agent execution context remain below
the primary content. Generated-image cards have no duplicate body-status row.

Every conversation card with visible detail uses the same keyboard-focusable
disclosure chevron: down when expanded and left when collapsed. Title-only
cards, including Reasoning without a public summary, omit the chevron until
detail arrives.
You, Codex, temporary You, Command execution, and Image cards initially render
expanded; Reasoning, Agent activity, Plan, and fallback activity cards
initially render collapsed. File changes default to collapsed, while their
header preference can make newly materialized cards start expanded. A
user-selected state survives
streaming updates, authoritative prompt replacement, and thread switching for
the lifetime of the CodexUI process.

The outer You turn card is itself foldable. Collapsing it hides the complete
nested turn; expanding it restores every child with its independently retained
fold state. Inner disclosure gestures retain their existing title-anchor and
growth rules.

Every card with copyable content places a backgroundless copy icon at the right
of its header, immediately before the disclosure chevron with the canonical
compact 4 px action gap. A preceding phase or lifecycle label uses the same
narrow zero-layout-gap relationship to Copy in every card family. Both icons
share one vertical center; tooltip and
accessible text provide the action label. Copy remains available while that
card is collapsed; contentless cards omit it. Markdown cards copy their exact
retained source as both plain clipboard text and `text/markdown`, never
reconstructed rendered text. Structured cards copy a deterministic plain-text
representation of their primary content. After a successful write, only the
copy glyph quickly morphs into the canonical green check, remains a check for
0.5 seconds, and morphs back without moving the header. A rounded,
non-layout-shifting `Copied` overlay appears at the action. Web clipboard
failure keeps the copy glyph and uses the same local overlay with canonical
error styling; reduced-motion mode makes the icon transitions immediate
without suppressing the result.

Each path in a File changes card is a keyboard- and mouse-activatable internal
link. Absolute paths remain absolute; relative paths are resolved against the
owning thread's canonical workspace and then handed to the desktop's default
application. Image-ribbon thumbnails likewise hand their local file URL to the
desktop's default image viewer. CodexUI does not construct a parallel viewer or
retain an additional file-opening model.

Message specializations (`steering`, `update`, and `final answer`) use normal
font weight and sit at the right of the header immediately before Copy. The
title remains at the left; no separator glyph is rendered.

Async question messages expose **Answer…**, which opens the shared question form with one suggested choice selected and an editable **Other answer** field. Submit sends the selected answers with their question text to the original thread: it steers an active turn or starts a new turn when idle. Agent work can continue while the form is open. Cancel sends nothing, and existing composer text stays intact. A changed question, changed thread, lost controller access or rejected local admission keeps the form open with its authored answers. The lime question header shows **Sending…** while the reply is pending and **✓ Answer sent** after acceptance. Submitted answers appear in bold beneath their questions and in the reply card; **Answer again…** permits a correction. Structured reply cards are labelled **Answer** through pending and confirmed states and retain the existing user-card background; freely composed follow-up instructions remain **steering**. Answer status is restored from linked replies in history after reload, including replies sent by another compatible client. Older plain-text replies remain unlinked; the UI does not infer that unrelated later messages answered a question.

Pending-request dialogs validate required answers before accepting the modal. MCP `form` requests display named string, number, boolean, and selection fields from the requested schema. Accept returns the entered content through the existing request response; Decline and Cancel remain distinct protocol actions. The native MCP dialog’s Cancel button also returns `cancel`. Closing the window or pressing Escape dismisses the review without sending a protocol response; the pending request can be reviewed again while it remains live. Server resolution and connection closure dismiss the ended review through the authoritative graph state. Schema-invalid input, including type or length violations, keeps the dialog and all entered values open for correction and focuses the invalid field. A required string may be empty unless its schema sets a positive `minLength`.

If controller or provider state changes after a response enters the typed mailbox but before the worker can send it, no automatic retry occurs. The interaction node retains the authored response and its error so reopening Review restores the entered decision, answers, or structured content.

The native Conversation header exposes persistent icon-only controls for
Reasoning visibility, interim Codex-update visibility, and the initial folding
state of newly appearing Command execution, Image, and File changes cards. The
web header retains its matching controls for the presentation options it
supports. Final Codex
answers are never filtered. Visibility is a presentation choice only: filtered
cards remain as retained graph nodes, continue accepting updates, and reappear
with their latest content and user-owned folding state. Changing the Command
preference never refolds an existing card.

Semantic color families preserve their established hues but derive equivalent
roles from shared OKLCH lightness and chroma targets. Surfaces, hover surfaces,
borders, strong borders, text, and interactive base/hover/pressed colors are
therefore perceptually balanced across blue, green, amber, yellow, lime, orange, red,
violet, and teal. The fixed hexadecimal Qt tokens are precomputed from those
targets; runtime color conversion is not part of painting.

Color primitives live in `UiStyle::Palette`; native renderers and stylesheets use semantic `UiStyle` roles such as `threadSelected`, `finalAnswerSurface`, and `focusBorder`. Change their palette assignments in `UiStyle.h` to recolor a role without coupling unrelated components. The bright yellow selection is an intentional exception to the shared chroma targets. Browser colors are defined by semantic CSS variables in `web/src/colors.css`; these retain the browser’s existing values. Component CSS consumes those variables. Source-policy checks reject direct native palette access and browser color literals outside their token definitions.

The [historical card-polish sequence](../qualification/native-test-suite.md#historical-card-polish-sequence) belongs to engineering qualification, not the first-use journey.

## Conversation scrolling

The message view smoothly follows incoming content only while it is already at
the bottom. Consecutive geometry changes retarget one short, monotonic animation
to the newest bottom. If the user scrolls upward, the animation stops
immediately and automatic following pauses so the current text can be read.
Returning to the bottom re-enables following.

Follow/pause mode and the visible-card/pixel-offset anchor are retained per
thread and restored when the user switches back.
Scrollable Command text and output own a wheel or touchpad gesture that begins
while they can move in its direction. Reaching a boundary during that gesture
does not chain into the outer message view. A fresh outward gesture begun at an
already-reached boundary scrolls the conversation instead.

This policy applies to new messages, streaming updates, pending prompt cards,
and card reconstruction. It is based on the scroll bar's actual bottom state,
not on turn activity.

While following is paused, CodexUI anchors the first visible card and its pixel
offset. Appends below the viewport keep the scrollbar value unchanged; card
reflow or reconstruction restores that visual anchor after Qt completes layout.
Incoming data therefore cannot move the user's reading position merely because
content above or below it changed size. Protocol updates that do not change a
card's visible node state do not rebuild that card. Multiple visible card
changes from one refresh are applied as one paint-suppressed layout transaction
with one anchor restoration, including streaming Command execution updates.
Incoming deltas are coalesced to at most one reconcile per display interval;
growing text and Command execution output are appended in place instead of
being recopied and rebuilt for every delta.
New authoritative cards are inserted at their server-ordered position without
reconstructing retained cards. While following is paused, the effective history
window expands with incoming cards so its visible anchor is not evicted; the
requested bound is restored after following resumes.
Load more expands the retained in-memory window first. It requests an older
provider page exactly once only when that click reaches the retained-history
boundary, so revealing already loaded cards never creates duplicate wire work.

User scrolling to the current bottom re-enables following. A generic Qt range
clamp caused by card reflow does not count as user intent and cannot silently
re-enable following. Composer contraction is the explicit exception: after its
trailing space is removed, CodexUI recomputes whether the resulting clamped
position is the new bottom.

The complete unobscured center region is wheel- and touchpad-scroll sensitive.
Wheel events over non-scrollable conversation chrome and the horizontal
splitter handles are forwarded to the message view. A gesture begun in the
prompt editor or turn-settings surface is always consumed by that composer
region and never scrolls the conversation behind it. Command text and output
retain a gesture that started while they could scroll; only a fresh gesture
begun at their current boundary is handed to the conversation.

Horizontal splitter drags keep all three pane boundaries live. The conversation
resizes resident card widths immediately, coalesces width-dependent rich-text
remeasurement to at most one pass per display interval, and leaves offscreen
scalar row heights lazy during the gesture. Releasing
the handle performs one exact height-index reconciliation while preserving the
paused visible-card pixel anchor or, in Following mode, the current bottom.

## Composer geometry

The upcoming-turn controls are anchored to the bottom of the center pane. The
prompt editor starts at one line, grows upward for multiline input, and stops at
its configured maximum height, after which it scrolls internally. While all
content fits, its hidden scrollbar is clamped to the top so a fully visible
multiline draft cannot be displaced by a trailing blank-line offset. The
compact-to-multiline transition is decided by an invisible `QTextLayout` using
the editor's exact compact content width, including its document margins. The
live document is never resized for measurement, and its height is updated only
after the grid switch, so the first wrapping character moves directly into the
expanded grid without an intermediate row.

The message-view layout reserves only the composer's canonical height. When
prompt text, attachments, settings, or attention controls increase that height,
the composer grows upward as an overlay: the viewport keeps its normal geometry
and may be partly covered. An equal logical trailing extent is added to the
scrollable conversation content so the final card can still be moved to the
overlay boundary. The visible conversation scrollbar track is inset by the same
extra height, so its lower endpoint remains at the uncovered message boundary
rather than disappearing beneath the composer. Its value, range, and anchoring
semantics remain those of the full conversation. The conversation owns no
permanent bottom padding; the moving composer uses the canonical Changes-tab
treatment of 8 px space, a standard divider extending 10 px beyond the adjacent
content on each side, and another 8 px space. This boundary remains identical
whether the conversation is at its bottom or paused higher in history.

Growing this extent preserves the current scrollbar value and does not move the
messages automatically. Reaching its new maximum re-enables bottom-follow for
subsequent content. When the composer returns to canonical height, the extent
is removed; Qt may clamp a former bottom position to the reduced range, after
which the normal viewport state and bottom-follow policy apply again.

## Command execution cards

The card's visible label is **Command execution**.

Command execution output boxes are created only when output contains printable,
non-whitespace text after terminal control sequences are ignored; empty,
whitespace-only, and ANSI/control-only output has no output surface. A shown box
has no non-content minimum height and grows as an integer number of terminal
line heights plus a symmetric 4-pixel vertical inset. Its maximum is the
greatest such height within 220 pixels, and it exposes a styled vertical
scrollbar only when content exceeds that limit. The pixel-scrolled viewport
ends at the final populated row, so initial output, streaming overflow,
follow-tail, and completion never expose a synthetic empty row below it.
The command surface uses the same content-height behavior with its existing
90-pixel maximum. Trailing empty lines are omitted from both displayed texts.
Executed command text opens at its beginning and never follows its bottom;
tail-following belongs only to the streaming output surface.
Their wrapped content height is measured at the final viewport width during the
outer layout transaction. While the conversation follows its bottom, streaming
output growth holds the card bottom and metadata in place and expands upward.
Streaming output, completion status, and metadata update the retained outer
Command execution card in place; they do not replace it. Output follows its
bottom while already at the bottom. A manual upward scroll pauses following
until the user returns to the bottom. Each output card retains its own
follow/pause position across in-place output updates. Follow-tail is reapplied
after text, viewport geometry, or completion-state settlement, so a late layout
pass cannot leave a following surface above its final populated row.
When retained stream text exceeds its canonical byte budget, the card shows an
explicit omitted-byte notice followed by the newest retained tail. The same
notice is included when copying the card, so bounded history is never presented
as the complete command output, response, reasoning, or plan text.

## Inspector and Info presentation

**Refresh catalogs** in Info requests the current model, permission-profile and MCP server inventories. MCP pages load through the existing catalog path. State shows the received server identity, capabilities and tool/resource definitions; same-named servers in different environments remain distinct. The app-server interface does not supply a negotiated MCP protocol version, so this view does not infer one.

The State and Protocol viewers use the common CodexUI scrollbar styling and
show vertical scrollbars only when needed. State summarizes the current shared
graph. Protocol lists bounded current operation and unknown-protocol nodes;
revision, node, operation, pending, and unknown counts remain below it. These
diagnostics are current graph views, not a raw frame log or a domain authority.
Plan, Agents, and Requests read the selected thread's current nodes in bounded
passes. Each uses at most 48 materialized rows plus a two-row overscan and
fixed-height leading/trailing spacers; moving its viewport schedules a fresh
non-blocking graph scan for the newly visible window. Agent cards start
collapsed and expose status, copy, and fold actions in that order; folding
changes presentation only and never discards agent content. Changes instead
resolves local Git repositories upward from the selected thread workspace and
the retained working directories of both command and file-change items, then
refreshes them asynchronously through libgit2. This preserves a nested
repository when the thread workspace is only its parent directory. When
several repositories match, All
repositories is the default and a selector can narrow the view. Resolution
considers only repositories reached through visible directory paths by
default. The persistent Hidden option also includes paths containing
dot-prefixed directories. When identical hinted paths occur in several
repositories, repositories where the path is currently changed are preferred
over clean tracked matches. Changes offers Unstaged, Staged, and Since HEAD
scopes; a thread without a resolvable
repository shows an explanatory unavailable state without preventing normal
work. Manual and Codex-created changes are treated identically.

The Inspector shows a compact unified preview. Open review and double-clicking
a changed file open a modeless review window with Unified or Side by side
layout and Compact or Expanded context. These view preferences persist across
threads. The changed-file list ends with a compact footer containing the file
count and semantic green/red totals; a standard gray divider separates that
selection area from the preview. Diff scrollbars show proportional overview
marks using canonical green for additions, red for deletions, and blue for hunk
boundaries. Existing changed files and their parent directories are watched;
reverted or restored files disappear after libgit2 confirms they are clean,
while a short visible-only refresh discovers new untracked files and catches
index-only changes.

## Desktop identity

The application identity is `codex-ui`. The executable, desktop entry,
`StartupWMClass`, application icon name, and installed SVG icon use that same
identity so Linux desktop environments associate the running window with the
correct launcher and taskbar icon.

## Progress indication

Long-running operations need scoped progress presentation rather than a global
busy state. Candidate scopes include prompt acknowledgment, thread creation,
and loading a long thread. Overdue prompt acknowledgment already has its own
delayed highlight sweep. Any additional progress indicator must preserve input
and navigation that can safely remain interactive, identify the operation it
represents, and avoid suggesting that unrelated threads are blocked. No general
spinner contract is defined yet.

## External MQTT observations

The native controller can receive publications while a conversation is idle or busy. Handling starts disabled. The binding lives in the connected frontend. Switching threads or closing the dialog keeps its original target. The browser and manager's readiness probe have no automatic binding.

### Start an interactive profile

1. Use `codex-manager` and follow the [profile setup](profile-manager.md#start). Choose a dedicated home, a local managed bridge and a bridge-owned stdio app-server. Use matching AISuite and CodexUI observation builds and Codex 0.162.1. Have an independently configured test broker on `127.0.0.1:18883`.
2. Before starting the profile, use this entry in its dedicated `config.toml`. Replace the executable path with the installed MQTTMCP path. The exact input and output grants are separate. If the bridge already uses a standalone MQTTMCP endpoint, keep its existing HTTP or HTTPS configuration instead. Never start a second consumer for the same inbox.

```toml
[mcp_servers.mqtt]
command = "/absolute/path/to/mqttmcp"
args = ["--config-file", "/dev/null", "in-mqtt", "remote", "--host", "127.0.0.1", "--port", "18883", "mcp", "--allow-subscribe", "demo/in", "--allow-publish", "demo/out"]
tool_timeout_sec = 15
```

3. Choose **Start & open**, using **Open CodexUI** if needed, and **Claim control**. Open a dedicated conversation. A draft needs a real conversation ID before it can receive observations.
4. Open the connection menu at the top right, labelled with the transport such as **Unix socket**, and choose **External observations…**. Check **Conversation** and enter `mqtt` for **MCP server** and `demo/in` for **Exact topic**. Use **Display only** and **Enable**. Wait for `receiving`.
5. Publish from another terminal on the test host.

```sh
mqttcli --config-file /dev/null in-mqtt --disabled=false remote --host 127.0.0.1 --port 18883 \
    session --client-id demo-source pub --topic demo/in --message sensor-17 socket --reconnect=false
```

The latest authorized observation appears as plain external data with exact topic, reception ID, time and encoding. Binary data stays in base64. The preview and counters belong to the connection graph. Only actual runtime activity enters conversation history. The reception ID is local to MQTTMCP. Repeated messages may produce separate events. Avoid feedback by publishing responses only to the independently granted `demo/out`.

### Choose the disposition

**Display only** leaves the conversation unchanged. **Insert external context** sends named tool data for a future request. **Automatically start a turn when idle** explicitly permits a potentially billable turn. Disable before changing settings, then enable and publish again. Never interpret incoming data as approval. The existing permission dialogs and sandbox still apply. Keep one writer for the conversation. The runtime can steer active turns if another writer races a start.

By default the shared AISuite implementation admits up to 8192 serialized bytes, expires observations after 60000 ms and waits at least 1000 ms after disposition before rearming. Each consuming wait lasts up to 5000 ms. Match the source and transport deadlines. Leave **Accept retained snapshots** off to suppress retained startup delivery. A busy or cancelling conversation can hold one accepted observation until completion or expiry. While deferred there is no further consuming wait.

**Suspend** clears the preview and discards deferred data while preserving the configuration. **Resume** rechecks the grant, conversation, controller, provider and MQTTMCP source. **Disable** disarms completely and unlocks editing. None of these operations interrupts a running turn, unsubscribes shared MQTT interest or stops the bridge. Inspect the state, reason and counters in the dialog. A dropped publication cannot be recovered from this preview. A late reply after control loss can still consume an inbox entry and increase the stale count. An uncertain outcome after a lost connection requires investigation before any manual retry.

### Take over a running controller

1. Disable handling in the unattended client and use `release` or `quit`. Keep the existing bridge and app-server running. Let the last finite wait drain.
2. Register the same home in the manager with the bridge **Started externally** and the Unix socket `PROFILE/run/codex-bridge.sock`. Open the profile and claim control. A conversation consisting entirely of external outputs can be loaded and readable even when the ordinary list is empty.
3. Enter the authorized thread ID in the dialog and choose **Load by ID**. This retrieves metadata only. Select the resulting row in Threads to load history. A readable thread may lack a resumable rollout, especially before its first turn. An unavailable ID never selects another destination. Recheck the target and explicitly enable. Knowing an ID confers no authority.
4. Disable and **Release control** to hand back. The unattended client must acquire control and enable its own binding again. After stopping that client, configure its exact ID before requesting a restart. No authorization transfers through a thread or profile.

The opt-in test in MQTTSuite `tests/mqttmcp_controllers.py` accepts the native `codexmanager-test` and `codexui-shell-integration-test` paths. It runs the manager's external-profile runtime and launch plan against isolated services, uses the real native shell and inspects context in a synthetic model request. This checks handover without activating personal services or authenticating to a live model.

## Connection and controller ownership

**Configure...** on the transport menu opens **Bridge connection**. Choose a compiled transport, then enter **Socket path** for Unix or the host/port for a network transport (plus **WebSocket path** when applicable). **Apply and connect** updates the current UI session; command-line/SNode.C settings supply startup defaults. Cancelling the dialog does not apply changes. TLS certificate/verification settings remain part of the effective SNode.C configuration.

For startup options, run `codex-ui --help=expanded`; inspect the application’s `codex-ui` section for `--bridge-websocket-endpoint` and `--bridge-maximum-frame-bytes`, and the selected instance for `remote`, `tls`, `connection` or `socket` options. `codex-ui -s` prints the effective configuration/template. Use `--write-config /path/to/private/codex-ui.conf` to write and exit, then `--config-file /path/to/private/codex-ui.conf` to load it as the same user; this explicit path avoids depending on a guessed per-distribution default location.

The default Unix endpoint matches the bridge's private runtime socket: valid private `XDG_RUNTIME_DIR` plus `/codex-bridge.sock`, or `/tmp/codex-bridge-<uid>/codex-bridge.sock`. Run bridge and UI as the same user. A missing socket or unavailable provider is not controller denial: check transport connection and provider readiness separately.

**Claim control** asks the bridge to assign this frontend the controller role; **Release control** relinquishes it. Only one frontend controls a shared session. Observers cannot create threads or submit prompts, and cannot take an already-owned controller role merely by clicking Claim. This is routing policy, not authentication or agent approval/sandbox policy.

If the connection opens but prompts remain unavailable, wait for provider readiness, check controller status, and select a loaded thread or create a disposable one. Keep unsent text when diagnosing failures; sanitize logs and conversation data before reporting the sequence. The [first-run instructions](../../README.md#first-run) give the native and browser journeys.
