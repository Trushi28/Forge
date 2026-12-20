# Forge plugin list

`forge plugin search <term>` reads this file first. Results from it are marked **listed**; repositories found only through GitHub's `forge-plugin` topic are marked **unlisted**. Being listed means someone looked at the plugin and its manifest when it was added. It is not an audit, and installing still shows every permission before you enable anything.

## Adding a plugin

Open a pull request that adds one row to the table below:

- **name**: the `name` from its `forge-plugin.toml`
- **repo**: an `https://` link to the repository or folder holding the manifest and the worker source
- **description**: one line
- **permissions**: exactly what the manifest asks for (`edit`, `read`, `open`, `status`, `panel`)

Keep one plugin per row and do not use `|` inside a cell; the search reads this table line by line. Tag the repository with the `forge-plugin` topic on GitHub as well.

| name | repo | description | permissions |
|------|------|-------------|-------------|
| autopairs | https://github.com/Trushi28/Forge/tree/main/plugins | Closes brackets and quotes, and steps over a closer you type (bundled: `make plugins`) | edit |
| statusbar | https://github.com/Trushi28/Forge/tree/main/plugins | Word count in the status bar (bundled) | read, status |
| hello-worker | https://github.com/Trushi28/Forge/tree/main/plugins | The smallest worker: says so on every save (bundled) | status |
