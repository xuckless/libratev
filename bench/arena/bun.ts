// Bun.serve, for context: a whole server. One process a thread, sharing the port, as Bun's docs scale it. No idle timeout (10 s by
// default), as no server here ends a silent connection.
Bun.serve({ port: Number(process.argv[2]), reusePort: true, idleTimeout: 0, routes: { "/plaintext": new Response("Hello, World!") } });
