import { createRequire } from 'node:module';

const libwt = createRequire(import.meta.url)('./index.js');

export const { Server, Client, Session, Stream } = libwt;
export default libwt;
