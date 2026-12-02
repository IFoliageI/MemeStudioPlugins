#!/usr/bin/env node
import fs from 'node:fs';
import path from 'node:path';
import readline from 'node:readline';

function resolveRuntimeConfig() {
  let url = process.env.MEMESTUDIO_MCP_URL || '';
  let token = process.env.MEMESTUDIO_MCP_TOKEN || '';

  if (!url || !token) {
    const dataRoot = process.env.MEMESTUDIO_DATA_DIR
      || path.join(process.env.LOCALAPPDATA || '', 'MemeStudio');
    const runtimePath = path.join(
      dataRoot, 'plugins', 'memestudio.universal-mcp', 'mcp-runtime.json'
    );
    try {
      const parsed = JSON.parse(fs.readFileSync(runtimePath, 'utf8'));
      if (!url && parsed.endpoint) url = parsed.endpoint;
      if (!token && parsed.token) token = parsed.token;
    } catch {
      // Fallback to default loopback port when runtime metadata is not present yet
    }
  }

  return {
    url: url || 'http://127.0.0.1:18288/mcp',
    token
  };
}

const rl = readline.createInterface({ input: process.stdin, crlfDelay: Infinity });

rl.on('line', async (line) => {
  const trimmed = line.trim();
  if (!trimmed) return;

  let reqId = null;
  try {
    const parsed = JSON.parse(trimmed);
    if (Object.prototype.hasOwnProperty.call(parsed, 'id')) {
      reqId = parsed.id;
    }
  } catch (err) {
    process.stdout.write(JSON.stringify({
      jsonrpc: '2.0',
      id: null,
      error: { code: -32700, message: `Parse error: ${err.message}` }
    }) + '\n');
    return;
  }

  const { url, token } = resolveRuntimeConfig();
  const headers = { 'Content-Type': 'application/json', 'Accept': 'application/json' };
  if (token) headers['Authorization'] = `Bearer ${token}`;

  try {
    const res = await fetch(url, { method: 'POST', headers, body: trimmed });
    if (res.status === 202 || res.status === 204) {
      return; // Notification accepted, no JSON-RPC response expected
    }
    const text = await res.text();
    if (text.trim().length > 0) {
      process.stdout.write(text.trim() + '\n');
    } else if (reqId !== null) {
      process.stdout.write(JSON.stringify({
        jsonrpc: '2.0',
        id: reqId,
        error: { code: -32000, message: `Empty HTTP ${res.status} response from MemeStudio MCP server` }
      }) + '\n');
    }
  } catch (err) {
    if (reqId !== null) {
      process.stdout.write(JSON.stringify({
        jsonrpc: '2.0',
        id: reqId,
        error: {
          code: -32001,
          message: `Failed to reach MemeStudio MCP server at ${url}: ${err.message}`
        }
      }) + '\n');
    }
  }
});
