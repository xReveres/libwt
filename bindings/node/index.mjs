import { createRequire } from 'node:module';

const libwt = createRequire(import.meta.url)('./index.js');

export const {
  Server,
  Client,
  Session,
  WebTransportError,
  WebTransportReceiveStream,
  WebTransportSendStream,
} = libwt;
export default libwt;
