# Using the board

`napkin open DIR`, or a click on the home screen, shows the artboards of a folder as cards, in the order of their file names. The app watches the folder. When any editor or agent saves a file, its artboard is drawn again. On Windows, use `Ctrl` in place of `Cmd` for every shortcut below.

- [Where your boards are](#where-your-boards-are)
- [Artboard files](#artboard-files)
- [Moving around](#moving-around)
- [Tools](#tools)
- [Editing an artboard](#editing-an-artboard)
- [When a save fails](#when-a-save-fails)

## Where your boards are

A board is saved where its artboards are. The folder you opened holds the `.html` files. A hidden folder in it, `.canvas-data`, holds the board: where each card is, notes, drawings, pictures. If you move or copy the folder, the whole board goes with it.

The app remembers every folder you open:

- **On the home screen**, which is what the app and `napkin open` start with, every board is a card with a picture of its first artboards, its folder, and when you last opened it. Click a card or press `Enter` to open it, move with the arrow keys, or type to search by name. **New board…** (`Cmd+N`) makes a folder in `~/Napkin`, or where you choose, and opens it. **Open folder…** (`Cmd+O`) opens a folder you already have. You can also drop a folder on the app's icon in the Dock, or use **Open With** in Finder.
- **The `⋯` on a card** has **Open in a new window** (also `Cmd` and click, or `Cmd+Enter`), **Show in Finder**, **Copy path** and **Remove from the list**. Removing never deletes files. A board whose folder was moved or deleted stays on the list, marked as gone, until you remove it.
- **On a board**, `Cmd+O` goes back to the home screen. The board and its server stay open behind it until you open another board, and `Esc` returns to it. A click on the board's name at the top left opens a menu with **All boards**, the folder of this board, and your other boards. A board you click there opens in a window of its own.
- **In a terminal**, `napkin boards` prints the same list, and `napkin open NAME` opens a board by the name of its folder. Boards that are older than the list are found with `napkin boards --scan`.

The list is one small file, `~/.napkin/boards.json`. The pictures on the home screen are next to it, in `~/.napkin/previews`. `NAPKIN_HOME` moves both.

Boards you open one after another in the same window share its port, so a connected agent works on the board that is open. Another window runs its own server on a free port, and the first one keeps `4318`. The menu under the board's name shows the address.

## Artboard files

An artboard is a normal HTML file with a fixed size: 1920×1080 if it does not say otherwise. It can name another size with `<meta name="canvas-viewport" content="1080x1350">`, or with a fixed `width` and `height` on the root element in CSS.

Link style sheets, fonts and pictures by relative paths (`./tokens.css`, `./assets/logo.svg`). When a shared style sheet changes, every artboard that uses it is drawn again.

Artboards are drawn, never executed: no JavaScript runs, and nothing is loaded from the web. Use HTML, CSS and inline SVG. [What looks different](DIFFERENCES.md) says how the result compares with Chrome.

## Moving around

| Input | What it does |
|---|---|
| Two fingers on the trackpad, `Space` and drag, or drag with the middle button | Move the board |
| Pinch, or `Cmd` and scroll | Zoom at the pointer |
| `Shift+1` | Show everything |
| `Shift+2` | Show the selection |
| `Shift+0` or `Cmd+0` | Zoom to 100% |
| `Cmd+=` and `Cmd+-` | Zoom in and out |
| `Tab` or `Shift+Tab` | Select the next or previous card in board order, including obscured cards, outside text and artboard editing |
| `Enter` | Open the selected artboard or edit the selected note, idea or text card |

On Windows, use `Ctrl+Left` and `Ctrl+Right` to move by word, or add `Shift` to select. `Ctrl+Backspace` and `Ctrl+Delete` remove words. `Ctrl+Home` and `Ctrl+End` reach the beginning and end of the text. A failed clipboard copy keeps the selected text in place on Cut.

### Windows rendering

The Windows host uses Direct3D 11 by default on graphics adapters. On a recognized software adapter such as WARP it draws directly to the CPU backbuffer. Use `$env:NAPKIN_GPU = "d3d"` in PowerShell to request Direct3D even on a software adapter, or `$env:NAPKIN_GPU = "cpu"` to choose CPU drawing. Run `Remove-Item Env:NAPKIN_GPU` to return to automatic selection. Direct3D can still fall back to the CPU after failures. Selecting Direct3D alone does not confirm a physical GPU.

## Tools

| Key | Tool | Key | Tool |
|---|---|---|---|
| `V` | Select | `I` | Idea (sticky note) |
| `H` | Hand | `C` | Connect (arrow between cards) |
| `A` | Area (region with a name) | `P` | Pen |
| `N` | Note | `S` | Shape |
| `M` | Marker (while no artboard is being edited) | `E` | Eraser |
| `T` | Text | `Delete` | Delete the selection |

- **Notes and stickies** are ready to type into. Double-click one to change it later. `Enter` starts a new line. `Esc`, `Cmd+Enter` or a click elsewhere keeps the text, and `Shift+Esc` drops it.
- **Text** puts plain text on the board where you click. Drag a corner to change its size.
- **Pen, Marker, Shape and Text** show their choices above the tool bar: five colours, and for Shape the figure (rectangle, ellipse, triangle, diamond, star, line, arrow). Select a drawing, shape or text and the same strip changes its colour.
- **The Eraser** removes the drawings, shapes, text, notes and stickies it passes over, never artboards or pictures. It has to touch the line itself, so rubbing inside an empty frame leaves the frame.
- Drawings and text that lie over a slide are selected before the slide.

| Shortcut | What it does |
|---|---|
| `Cmd+Z` and `Cmd+Shift+Z` | Undo and redo |
| `Cmd+A` | Select every card |
| `Cmd+E` | Export the deck as a PDF ([modes](CLI.md#pdf-export)) |
| `Cmd+Shift+L` | Change between light and dark |

The shortcuts also work on a Russian (ЙЦУКЕН) keyboard layout.

Agents read what you put on the board as data: `board_get` returns every note, text, shape and stroke with its position, colour and points. `artboard_shot` draws only the HTML file, so a mark over a slide is not in the agent's screenshot. To point an agent at one element, pin a note to it with `M` while you edit the artboard.

## Editing an artboard

Double-click an artboard, or select it and press `Enter`. You are now inside it, and what you change is written into its file.

| Input | What it does |
|---|---|
| Point at an element | Shows its outline, tag and size |
| Click | Selects it: a blue frame with 8 handles, distances, and a small panel with its styles |
| Drag the element | Moves it, written as `transform: translate(…)` in its `style` |
| Drag a handle | Changes its `width` and `height` |
| `←` `↑` `→` `↓` | Move it by 1 px, with `Shift` by 10 px |
| Double-click a text, or `Enter` | Edit the text in place, also with input methods for other scripts |
| `Cmd+Enter` or `Esc` | Keep the new text |
| `Shift+Esc` | Drop the new text |
| `Cmd+B` and `Cmd+I` | Bold and italic on or off |
| `Cmd+Shift+H` | Hide the element |
| `Delete` | Remove the element |
| `Cmd+Shift+C` | Copy `file:line` of the element, to paste into an agent's chat |
| `M` | Pin an `@agent` note to the element. Agents get it when you click away, and the first to take it keeps it |
| `Esc` | One step out: from the text to the element, to the artboard, to the board |

Every edit changes only its own bytes in the `.html` file: the text, the `style` attribute, or the element. All other markup, the order of attributes and the indentation stay as they were. Undo brings back the exact bytes of your own edit; what an agent wrote since stays.

## When a save fails

A change that cannot be written to disk is never dropped without a message.

- **In the app**, the status shows "Not saved, retrying" with the reason until the save works. The app tries again every few seconds. It also tries files it could not read again when its window comes to the front.
- **In the browser**, a card you moved stays where you put it and gets a dashed outline. A banner says how many changes are not saved, which file failed and why. The status says "not saved" instead of "live". The positions are kept in the browser, so they survive a reload. **Retry** saves them, **Copy layout** copies them as JSON, and **Discard** goes back to the saved board. If the board itself cannot be loaded, the last one stays on the screen. An artboard that cannot be drawn says so on its card, with the reason and a **Retry**.
- **Backups.** A save that removes three or more cards at once, or the last card, first keeps the old board in `.canvas-data/projects/<project>/backups/`. The newest 20 are kept. To bring one back, pass its `cards` and `edges` to [`board_restore`](MCP.md#all-tools).
