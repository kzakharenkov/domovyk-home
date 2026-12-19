# apps-script/domovyk/ — the optional Google cloud

> Українською: [README.uk.md](README.uk.md)

Remote pages, Telegram alerts, history in a spreadsheet, the energy manager and the "controller offline"
watchdog — all running in **your own** Google account, in a copy of the template spreadsheet. Nothing goes
through our servers.

## Design: a shell + a signed bundle

The Apps Script API is not available from inside a script, so the code does not rewrite itself — **the shell
downloads and runs a signed bundle**:

| Folder | What | Where it goes |
|---|---|---|
| `shell/` | the shell: `doGet`/`doPost`, `api()` for the pages, trigger wrappers, the loader, signature check (`ecdsa.js`), the menu and the setup wizard (`setup.js`, `wizard.html`) | bound to the template spreadsheet (`clasp push`) |
| `cloud/` | all the logic and pages | `tools/publish/build_cloud_bundle.py` → `domovyk-cloud.js` + `manifest.json` + `manifest.sig.b64`, attached to the GitHub release |

- **Install / "Update":** manifest + signature (ECDSA P-256, the project's offline key) → bundle → SHA-256 → a
  file on your Drive ("Domovyk — cloud part"), the hash in the script properties. An older version is never
  installed over a newer one.
- **Every run:** the bundle comes from the cache (~0.1 s) or from Drive (~2.3 s), the hash is always checked,
  then `new Function(bundle)`. The cache is refreshed in advance from the code already in memory.
- **Tampering** (on Drive or in the cache): changed code is not run; the same version is restored from the
  source, with an alert in Telegram. A daily check by trigger and a button in the wizard.
- **"Roll back":** switches to the previous bundle (kept on Drive).
- **The bundler:** `createTemplateFromFile` → `bundleTemplate_` (pages from `__HTML`), `include('common')` is
  inlined, `google.script.run` → `__gsr` (a proxy to the shell's `api(name, args)`).
- **Two deployments, made by hand** (step 3 of the wizard): "Anyone" — for the controller and the chat with
  `?k=`; "Only me" — for the pages. Pages are served only to the owner (`Session.getActiveUser()`); without a
  login only `assistantChat`/`assistantConfirm` work. Changes to the **shell** need a new version of both
  deployments; changes to the bundle do not.
- **Controller key** `?ck=` (stored as SHA-256 in the properties); firmware 1.1.79+ (any 2.x), the field is in
  `settings.html`.

The bundle source is the latest GitHub release of `kzakharenkov/domovyk-home` (`BUNDLE_SOURCE` in
`shell/shell.js`).

## For users

Open the template spreadsheet from the site ("Your cloud on Google"), make a copy, run
"🏠 Domovyk → Set up" and follow the wizard: it installs the bundle, asks for the Telegram bot, and shows the
address to paste into the controller's settings.

## For developers

```bash
python tools/publish/build_cloud_bundle.py <output folder> <release-signing.pem>
cd apps-script/domovyk/shell && npx -y @google/clasp push --force   # your own test spreadsheet
```

To test your own changes, point `BUNDLE_SOURCE` at your fork and sign the bundle with your own key (add your
public key to `RELEASE_PUBKEYS` in `shell/ecdsa.js`).

**HtmlService:** do not use `//` inside JS template literals in the pages — HtmlService breaks them.
