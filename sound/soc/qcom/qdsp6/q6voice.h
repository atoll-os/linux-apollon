/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _Q6_VOICE_H
#define _Q6_VOICE_H

enum q6voice_path_type {
	Q6VOICE_PATH_VOICE		= 0,
	Q6VOICE_PATH_VOIP		= 1,
	Q6VOICE_PATH_VOLTE		= 2,
	Q6VOICE_PATH_VOICE2		= 3,
	Q6VOICE_PATH_QCHAT		= 4,
	Q6VOICE_PATH_VOWLAN		= 5,
	Q6VOICE_PATH_VOICEMMODE1	= 6,
	Q6VOICE_PATH_VOICEMMODE2	= 7,
	Q6VOICE_PATH_COUNT
};

struct q6voice;

struct q6voice *q6voice_create(struct device *dev, bool cvd_v2_3);
int q6voice_start(struct q6voice *v, enum q6voice_path_type path, bool capture);
int q6voice_stop(struct q6voice *v, enum q6voice_path_type path, bool capture);

int q6voice_get_port(struct q6voice *v, enum q6voice_path_type path,
		     bool capture);
void q6voice_set_port(struct q6voice *v, enum q6voice_path_type path,
		      bool capture, int index);

u32 q6voice_get_topology(struct q6voice *v, enum q6voice_path_type path,
			 bool capture);
void q6voice_set_topology(struct q6voice *v, enum q6voice_path_type path,
			  bool capture, u32 topo);

/* calibration sets: 0 none, 1 handset, 2 speaker; a change during a call applies at once */
unsigned int q6voice_get_cal_set(struct q6voice *v, enum q6voice_path_type path);
int q6voice_set_cal_set(struct q6voice *v, enum q6voice_path_type path, unsigned int set);
/* the in-call ports: the far end's voice out (record), sound to the far end in (music) */
bool q6voice_get_incall(struct q6voice *v, enum q6voice_path_type path, bool music);
int q6voice_set_incall(struct q6voice *v, enum q6voice_path_type path, bool music, bool on);
bool q6voice_get_tx_mute(struct q6voice *v, enum q6voice_path_type path);
int q6voice_set_tx_mute(struct q6voice *v, enum q6voice_path_type path, bool mute);
/* VoiceMMode1's path carries the calls of the modem's second line instead of the first's */
bool q6voice_get_second_line(struct q6voice *v);
int q6voice_set_second_line(struct q6voice *v, bool second);

#endif /* _Q6_VOICE_H */
