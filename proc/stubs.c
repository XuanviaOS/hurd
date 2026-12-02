/* By-hand stubs for some RPC calls
   Copyright (C) 1994,96,99,2000 Free Software Foundation, Inc.

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation; either version 2, or (at
   your option) any later version.

   This program is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA. */

#include <pthread.h>
#include <stdlib.h>
#include <hurd/hurd_types.h>
#include <mach/message.h>
#include <signal.h>
#include <string.h>
#include <assert-backtrace.h>
#include <stdio.h>

#include "proc.h"

/* From hurd/msg.defs: */
#define RPCID_SIG_POST 23000
#define RPCID_SIG_POST_CHLD 23025


struct msg_sig_post_request
{
  mach_msg_header_t head;
  mach_msg_type_t signaltype;
  int signal;
  mach_msg_type_t sigcode_type;
  natural_t sigcode;
  mach_msg_type_t refporttype;
  mach_port_name_inlined_t refport;
};

struct msg_sig_post_chld_request
{
  struct msg_sig_post_request base;
  mach_msg_type_t childtype;
  pid_t child;
  mach_msg_type_t statustype;
  int status;
};

/* Send the Mach message indicated by msg_spec.  */
static void *
blocking_message_send (void *arg)
{
  mach_msg_header_t *const req = arg;
  error_t err;

  pthread_setname_np (pthread_self (), "message_send");

  err = mach_msg (req, MACH_SEND_MSG, req->msgh_size, 0,
		  MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);

  switch (err)
    {
      /* These are the codes that mean a pseudo-receive modified
	 the message buffer and we might need to clean up the send rights.
	 None of them should be possible in our usage.  */
    case MACH_SEND_TIMED_OUT:
    case MACH_SEND_INTERRUPTED:
    case MACH_SEND_INVALID_NOTIFY:
    case MACH_SEND_NO_NOTIFY:
    case MACH_SEND_NOTIFY_IN_PROGRESS:
      assert_perror_backtrace (err);
      break;

    default:			/* Other errors are safe to ignore.  */
      break;
    }

  free (req);

  return 0;
}

static struct msg_sig_post_request
make_signal_request (mach_port_t msgport, int signal, int sigcode,
		     mach_port_t refport)
{
  return (struct msg_sig_post_request)
  {
    .head = {
      /* Message header: */
      .msgh_bits = (MACH_MSGH_BITS_COMPLEX
       | MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND,
			 MACH_MSG_TYPE_MAKE_SEND_ONCE)),
      .msgh_size = sizeof (struct msg_sig_post_request),
      .msgh_remote_port = msgport,
      .msgh_local_port = MACH_PORT_NULL,
      .msgh_seqno = 0,
      .msgh_id = RPCID_SIG_POST,
    },
    .signaltype = {
      /* Type descriptor for signo */
      .msgt_name = MACH_MSG_TYPE_INTEGER_32,
      .msgt_size = 32,
      .msgt_number = 1,
      .msgt_inline = TRUE,
      .msgt_longform = FALSE,
      .msgt_deallocate = FALSE,
      .msgt_unused = 0
    },
    /* Signal number */
    .signal = signal,
    /* Type descriptor for sigcode */
    .sigcode_type = {
      .msgt_name = MACH_MSG_TYPE_INTEGER_32,
      .msgt_size = 32,
      .msgt_number = 1,
      .msgt_inline = TRUE,
      .msgt_longform = FALSE,
      .msgt_deallocate = FALSE,
      .msgt_unused = 0
    },
    /* Sigcode */
    .sigcode = sigcode,
    .refporttype = {
      /* Type descriptor for refport */
      .msgt_name = MACH_MSG_TYPE_COPY_SEND,
      .msgt_size = 8 * sizeof(mach_port_name_inlined_t),
      .msgt_number = 1,
      .msgt_inline = TRUE,
      .msgt_longform = FALSE,
      .msgt_deallocate = FALSE,
      .msgt_unused = 0
    },
    .refport = {
      .name = refport
    }
  };
}

static void
send_signal_request (mach_msg_header_t *message)
{
  mach_msg_size_t size = message->msgh_size;
  error_t err = mach_msg (message, MACH_SEND_MSG|MACH_SEND_TIMEOUT, size, 0,
		  MACH_PORT_NULL, 0, MACH_PORT_NULL);
  switch (err)
    {
    case MACH_SEND_TIMED_OUT:
      /* The send could not complete immediately, and we do not want to
	 block.  We'll fork off another thread to do the blocking send.
	 The message buffer was modified by a pseudo-receive operation, so
	 we need to copy its modified contents into a malloc'd buffer.  */
      {
	mach_msg_header_t *copy = malloc (size);
	if (copy)
	  {
	    pthread_t thread;
	    error_t err;
	    memcpy (copy, message, size);
	    err = pthread_create (&thread, NULL, blocking_message_send, copy);
	    if (!err)
	      pthread_detach (thread);
	    else
	      {
		free (copy);
		errno = err;
		perror ("pthread_create");
	      }
	  }
	break;
      }

      /* These are the other codes that mean a pseudo-receive modified
	 the message buffer and we might need to clean up the send rights.
	 None of them should be possible in our usage.  */
    case MACH_SEND_INTERRUPTED:
    case MACH_SEND_INVALID_NOTIFY:
    case MACH_SEND_NO_NOTIFY:
    case MACH_SEND_NOTIFY_IN_PROGRESS:
      assert_perror_backtrace (err);
      break;

    default:			/* Other errors are safe to ignore.  */
      break;
    }
}

void
send_signal (mach_port_t msgport, int signal, int sigcode, mach_port_t refport)
{
  struct msg_sig_post_request message =
    make_signal_request (msgport, signal, sigcode, refport);
  send_signal_request (&message.head);
}

void
send_sigchld (struct proc *child, int sigcode, int status)
{
  struct proc *parent = child->p_parent;

  if (!parent->p_sigchld_details)
    {
      send_signal (parent->p_msgport, SIGCHLD, sigcode, parent->p_task);
      return;
    }

  struct msg_sig_post_chld_request message =
    { .base = make_signal_request (parent->p_msgport, SIGCHLD, sigcode,
				   parent->p_task),
      .child = child->p_pid, .status = status };
  message.base.head.msgh_bits = (MACH_MSGH_BITS_COMPLEX
				| MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND, 0));
  message.base.head.msgh_id = RPCID_SIG_POST_CHLD;
  message.base.head.msgh_size = sizeof message;
  message.childtype = message.statustype = message.base.signaltype;
  send_signal_request (&message.base.head);
}
