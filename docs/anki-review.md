# Anki Review

CrossInk can show Anki cards that are due today and record your answers. It
needs **anki-bridge**, a small service that runs next to your sync server
(crosspoint-sync) and talks to AnkiWeb. The reader never talks to AnkiWeb
itself, and it does not schedule cards: Anki does that when the bridge
replays your answers.

## How it flows

1. **Sync Books**, **Sync Clippings** (both in **File Transfer → Sync Server**)
   or **Sync Folder** sync as before. When clippings sync is on, they then:
   - uploads `grades.log` (`PUT /anki/grades`), and deletes it once accepted;
   - waits for the bridge to sync AnkiWeb and build a new queue (`GET /anki/ready`);
   - downloads `queue.jsonl` and any card images not already on the SD card;
   - swaps the new queue in and deletes images no card uses any more.
2. **Home → Anki Review** shows the cards. The entry appears once a queue exists.
3. The next sync sends your answers. A card that was reviewed in another Anki
   app after the queue was built keeps that review; the reader's answer is dropped.

A server without the bridge answers 404, which the sync shows as nothing to do.

## Buttons

| Side | Back | Confirm | Left | Right |
| --- | --- | --- | --- | --- |
| Question | Exit | Flip card | Bad card | Flip card |
| Answer | Again | Hard | Good | Easy |

On touch devices (X4 Pro, Sticky) the same actions are on-screen buttons under
the card: **Exit · Bad card · Flip card** on the question, and **Again · Hard ·
Good · Easy** on the answer, worst to best from left to right. Tapping the card
itself does nothing, so it cannot flip by accident; swipe up or down to page.

The side buttons (and Up/Down) page through a card longer than one screen.
**Again** brings the card back after 10 other answers. **Bad card** asks for
confirmation, then suspends the card in Anki and tags it `crossink-rejected`.

## Files

All under `/.crosspoint/anki/`:

| File | Contents |
| --- | --- |
| `queue.jsonl` | Header line `{"v":1,"b":batch,"n":cards,"ni":images}`, then one card per line: `{"cid","deck","f","k","img"}`. In `f`/`k`, a line that is `\u001e` + N is image N of `img`. Lines are under 15 000 bytes. |
| `media/<20 hex>.bmp` | 1-bit Floyd–Steinberg dithered BMPs, sized by the bridge to the screen width. |
| `grades.log` | One `cid,batch,ease,unix_ms,took_ms` line per answer (ease 0 = Bad card, 1–4 = Again..Easy), synced to the SD card after each answer. |
| `progress.bin` | `anki::Progress` (src/anki/AnkiSession.h): position in the queue and the Again list. Reset for each new batch. |

## Memory

The review screen allocates one 16 KiB line buffer for the card on screen
(card text is parsed in place, not copied) and a row list of a few hundred
bytes. Images are streamed from the SD card row by row while drawing. Sync
allocates the same 16 KiB buffer plus a 3 KiB grade page, and up to 25 bytes
per distinct image name.

## Verify on hardware

1. Run anki-bridge (see its README) and check `GET /anki/status` with your
   sync credentials.
2. On the X4: File Transfer → Sync Server → **Sync Clippings** (or **Sync Books**).
   The result screen shows an **Anki** row with the number of cards.
3. Home → Anki Review: cards show with the reader font; CJK wraps per character.
4. Answer a few cards, sync again, and check in desktop Anki (Browse →
   Card Info) that the reviews arrived.
