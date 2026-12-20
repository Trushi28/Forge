// markdown.fs: small helpers for writing Markdown.
// Copy to ~/.config/forge/scripts/ and it loads within a second.

// Alt+B / Alt+I wrap the selection; with nothing selected they do nothing
// and the key keeps its usual meaning.
on keypress Alt+B {
    wrap selection with "**" and "**"
}

on keypress Alt+I {
    wrap selection with "_" and "_"
}

// Ctrl+P → "Markdown: Link from selection"
command "Markdown: Link from selection" {
    replace selection with "[" + selection + "](https://)"
}

command "Markdown: Insert table" {
    insert "| Column | Column |\n|--------|--------|\n|        |        |\n"
}

// A status bar segment, redrawn as you move.
widget "Markdown" in status {
    text "md " + language
}
