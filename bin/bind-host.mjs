// Preload for bridge/server.mjs: bind every numeric-port server.listen() to
// $BIND_HOST (default 127.0.0.1) instead of the hard-coded 0.0.0.0.
import net from 'node:net';
const host = process.env.BIND_HOST || '127.0.0.1';
const orig = net.Server.prototype.listen;
net.Server.prototype.listen = function (...args) {
  if (args.length > 0 && typeof args[0] === 'object' && args[0] !== null) {
    if (!('path' in args[0]) && !('fd' in args[0]) && !('handle' in args[0])) {
      args[0] = { ...args[0], host };
    }
  } else if (typeof args[0] === 'number') {
    if (args.length === 1) {
      args = [args[0], host];
    } else if (typeof args[1] === 'function' || typeof args[1] === 'number') {
      args = [args[0], host, ...args.slice(1)];
    } else {
      args = [args[0], host, ...args.slice(2)];
    }
  }
  return orig.apply(this, args);
};
