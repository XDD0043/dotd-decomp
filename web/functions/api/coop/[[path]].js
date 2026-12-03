// Cloudflare Pages Function: forwards /api/coop/* to the COOP_SIGNAL Service Binding (dotd-coop-signal Worker).
// Keeps signaling same-origin at https://spyro-dotd.pages.dev/api/coop (zero CORS preflight, zero workers.dev exposure).
export async function onRequest(context) {
  const { request, env } = context;
  if (!env.COOP_SIGNAL) {
    return new Response(
      JSON.stringify({ error: "COOP_SIGNAL service binding is not configured on this Pages project" }),
      { status: 500, headers: { "Content-Type": "application/json", "Cache-Control": "no-store" } }
    );
  }
  const url = new URL(request.url);
  const stripped = url.pathname.replace(/^\/api\/coop(?=\/|$)/, "") || "/";
  const targetUrl = new URL(stripped + url.search, url.origin);
  const forwarded = new Request(targetUrl.toString(), request);
  return env.COOP_SIGNAL.fetch(forwarded);
}
