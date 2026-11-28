# The Messer logo

<img src="messer.svg" width="96" alt="Messer logo">

The Hebrew letter **mem** (מ), the first letter of מֶסֶר (*message*), the word
Messer is named after, with a code prompt `>` in its open corner: a message
and code in one mark.

| | |
|---|---|
| Teal (tile) | `#0F766E` |
| Amber (prompt) | `#FBBF24` |
| White (mem) | `#FFFFFF` |

## Files

| File | Use |
|---|---|
| `messer.svg` | the mark, any size from 48 px up |
| `messer-small.svg` | the same shapes with thicker strokes, for 16–32 px (file icons) |
| `messer-wordmark.svg` | the mark with the name beside it |
| `messer-<size>.png` | 16 to 512 px renders |
| `messer.ico` | Windows icon (16–256 px), built into `messer.exe` |

The PNGs, the `.ico` and the VS Code extension's icons are made from the same
shapes by `tools/logo.ps1`; run it again after changing the mark:

```
powershell -File tools\logo.ps1
```

Keep the mark on its teal tile, don't stretch or recolor it, and leave some
space around it.
