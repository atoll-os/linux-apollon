/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _Q6_MVM_H
#define _Q6_MVM_H

#include <linux/types.h>
#include "q6voice.h"

struct q6voice_session;

struct q6voice_session *q6mvm_session_create(enum q6voice_path_type path);
void q6mvm_set_mailbox(dma_addr_t adsp, dma_addr_t pcie, size_t size);
int q6mvm_send_mailbox_config(void);
void q6mvm_set_wake(int (*wake)(bool on));
int q6mvm_wake(bool on);

int q6mvm_attach(struct q6voice_session *mvm, struct q6voice_session *cvp,
		 bool state);
int q6mvm_start(struct q6voice_session *mvm, bool state);

#endif /* _Q6_MVM_H */
