#ifndef FAKE_SYS_MSGBUF_H
#define FAKE_SYS_MSGBUF_H

#define MSG_MAGIC 0x063061
struct msgbuf {
	int msg_magic, msg_size, msg_bufx, msg_bufr;
	char *msg_bufc;
};
extern struct msgbuf *msgbufp;

#endif
