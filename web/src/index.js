/**
 * Bambu Cloud Monitor — Cloudflare Worker
 *
 * Serves static HTML/JS/Tailwind assets from ./public.
 * No secrets or connection details are stored or returned by this Worker;
 * users enter all BunkerM connection details in their own browser (localStorage).
 */

export default {
  async fetch(request, env) {
    return env.ASSETS.fetch(request);
  },
};
