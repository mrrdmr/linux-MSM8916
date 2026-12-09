/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _Q6_VOICE_H
#define _Q6_VOICE_H

#include <linux/bits.h>

enum q6voice_path_type {
	Q6VOICE_PATH_VOICE	= 0,
	/* TODO: Q6VOICE_PATH_VOIP	= 1, */
	/* TODO: Q6VOICE_PATH_VOLTE	= 2, */
	/* TODO: Q6VOICE_PATH_VOICE2	= 3, */
	/* TODO: Q6VOICE_PATH_QCHAT	= 4, */
	/* TODO: Q6VOICE_PATH_VOWLAN	= 5, */
	/* TODO: Q6VOICE_PATH_VOICEMMODE1	= 6, */
	/* TODO: Q6VOICE_PATH_VOICEMMODE2	= 7, */
	Q6VOICE_PATH_COUNT
};

struct q6voice;

struct q6voice *q6voice_create(struct device *dev);
int q6voice_start(struct q6voice *v, enum q6voice_path_type path, bool capture);
int q6voice_stop(struct q6voice *v, enum q6voice_path_type path, bool capture);

int q6voice_get_port(struct q6voice *v, enum q6voice_path_type path,
		     bool capture);
void q6voice_set_port(struct q6voice *v, enum q6voice_path_type path,
		      bool capture, int index);

enum q6voice_session_name {
	Q6VOICE_SESSION_CS,	/* "default modem voice" */
	Q6VOICE_SESSION_VOLTE,	/* "default volte voice" */
};

/* In-call record taps */
#define Q6VOICE_RECORD_RX	BIT(0)	/* downlink, on VOICE_RECORD_RX */
#define Q6VOICE_RECORD_TX	BIT(1)	/* uplink, on VOICE_RECORD_TX */

int q6voice_get_session(struct q6voice *v, enum q6voice_path_type path);
int q6voice_set_session(struct q6voice *v, enum q6voice_path_type path,
			int session);
int q6voice_get_record(struct q6voice *v, enum q6voice_path_type path);
int q6voice_set_record(struct q6voice *v, enum q6voice_path_type path,
		       int mask);
int q6voice_get_playback(struct q6voice *v, enum q6voice_path_type path);
int q6voice_set_playback(struct q6voice *v, enum q6voice_path_type path,
			 bool state);
int q6voice_get_tx_mute(struct q6voice *v, enum q6voice_path_type path);
int q6voice_set_tx_mute(struct q6voice *v, enum q6voice_path_type path,
			bool mute);

#endif /*_Q6_VOICE_H */
