# Upstream web app

A built copy of the Vacuula web app (`app/dist` from https://github.com/vacuula/vacuula,
version in `VERSION`), AGPL-3.0 like the rest of this project. `scripts/prebuild.py`
gzips everything here into the firmware, with two changes made on the way:

- `index.html` gets a small script that adds this port's credit (and link, once
  `PORT_URL` is set in `include/config.h`) under the server version on the
  settings page.
- Manifests from before 1.1.1 get their `/web` paths pointed at `/`.

The files in this folder stay exactly as upstream built them.

The server side implements the 1.1.1 API. It also works with the 1.1.0 web app,
which doesn't use the one route 1.1.1 added.

## Updating to another release

Replace every file here with that release's build, then put the version number in
`VERSION` (for example `1.1.1`). Either way below gives you the same files.

From the official Docker image, without running it:

    docker create --name vac ghcr.io/vacuula/vacuula:1.1.1
    docker cp vac:/server/web ./web
    docker rm vac

Or build it from the release's source, the way upstream's Dockerfile does
(needs Node 22 and pnpm):

    cd vacuula-1.1.1/app
    pnpm install --frozen-lockfile
    pnpm vite build

The build is in `dist/`. Copy its contents here (not the `dist` folder itself), so
that `index.html` sits directly in `webapp/`.

Releases newer than the API version above may need server changes as well.
