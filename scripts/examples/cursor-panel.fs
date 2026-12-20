// cursor-panel.fs: a panel that follows the cursor, plus variables.
// The "plugin" panel (right side by default) appears as soon as a widget
// has something to show.

widget "Cursor" {
    text "file:  " + file
    text "lang:  " + language
    text "at:    " + cursor
    text "word:  " + word
    text "note:  " + note
}

// Variables belong to the script and keep their value between runs.
on open {
    note = "opened " + file
}

on save {
    note = "saved at line " + lineno
    status "saved " + file
}

command "Cursor: Remember this word" {
    note = "remembered " + word
    notify "remembered " + word
}
