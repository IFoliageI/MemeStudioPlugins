#!/usr/bin/env node
import net from 'node:net';

const PIPE_NAME = process.env.MEMESTUDIO_SKILL_PIPE || '\\\\.\\pipe\\MemeStudio.UniversalSkill.v1';

function printUsageAndExit(code = 1) {
  console.error('Usage: node memestudio-skill.mjs <operation> [json_arguments]');
  console.error('Operations: status | inspect | models | replace | draw | retouch');
  process.exit(code);
}

const [, , operation, rawArgs] = process.argv;
if (!operation || operation === '--help' || operation === '-h') {
  printUsageAndExit(operation ? 0 : 1);
}

let argsObj = {};
if (rawArgs && rawArgs.trim().length > 0) {
  try {
    argsObj = JSON.parse(rawArgs);
  } catch (err) {
    console.error(JSON.stringify({ ok: false, error: `Invalid JSON arguments: ${err.message}` }));
    process.exit(1);
  }
}

const payload = JSON.stringify({ operation, arguments: argsObj }) + '\n';

const client = net.createConnection(PIPE_NAME, () => {
  client.write(payload, 'utf8');
});

let buffer = '';
client.setEncoding('utf8');

client.on('data', (chunk) => {
  buffer += chunk;
  const nl = buffer.indexOf('\n');
  if (nl !== -1) {
    const line = buffer.slice(0, nl).trim();
    client.end();
    try {
      const parsed = JSON.parse(line);
      console.log(JSON.stringify(parsed, null, 2));
      process.exit(parsed.ok ? 0 : 1);
    } catch {
      console.log(line);
      process.exit(0);
    }
  }
});

client.on('error', (err) => {
  console.error(JSON.stringify({
    ok: false,
    error: `Failed to connect to MemeStudio Universal Skill pipe (${PIPE_NAME}): ${err.message}. Ensure MemeStudio is running and the universal-skill plugin is enabled.`
  }, null, 2));
  process.exit(1);
});

client.on('end', () => {
  if (buffer.trim().length > 0) {
    try {
      const parsed = JSON.parse(buffer.trim());
      console.log(JSON.stringify(parsed, null, 2));
      process.exit(parsed.ok ? 0 : 1);
    } catch {
      console.log(buffer.trim());
    }
  }
});
