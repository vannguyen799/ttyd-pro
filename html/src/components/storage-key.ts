// localStorage belongs to an origin, and one origin may serve several
// ttyd-pros under paths of their own (a --base-path behind a proxy, Kasa's
// /term/<device>/). What belongs to one terminal server — its tab layout and
// that layout's revision, its saved credential, per-session drafts — is keyed
// by the page's path, so one server's tabs are never pushed to another's /tabs
// and one server's credential never replayed to another. At the root the key
// is the bare name, as before, so a ttyd served at `/` keeps what it saved.
const base = window.location.pathname.replace(/[/]+$/, '');

export function scopedKey(name: string): string {
    return base ? `${name}@${base}` : name;
}
