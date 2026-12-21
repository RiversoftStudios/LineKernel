/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: Copyright (C) 2026 Riversoft Studios */

#include "LineCommand.h"
#include "LineInput.h"
#include "LineRenderer.h"
#include "LineFilesystem.h"
#include "printf.h"
#include "str.h"
#include "panic.h"

#ifdef CONFIG_COMMAND

#define COMMAND_PS1 " : "

static void command_initialize(void)
{
	/* This is a reference to another operating system. E-mail me if you know which one :) */
	terminal_writestring("\n"
		"Developer Command\n"
		"\n"
		"To return to LineCoreOS, run:\n"
		"\n"
		"  exit\n"
		"\n"
		"To use this, COMMAND must be enabled.\n"
		"Please check your kernel config if this does not load.\n"
		"\n"
		"In the Developer Command, it is possible to:\n"
		"- look at kernel internals\n"
		"- do low-level maintenance\n"
		"- IT WOULD BE NICE IF THERE\n"
		"  WAS ANOTHER EXAMPLE HERE\n"
		"- crash the operating system!\n" "\n" "Have fun and send patches!\n" "\n");
}

/* Even though this is unsafe, it is not important because this is for DEVELOPERS. */
static void command_gets(char* buffer)
{
	char temporary;
	int i = 0;

	for (;;) {
		temporary = get_char();
		if (temporary == '\0')
			continue;
		terminal_write_for_char(temporary);
		if (temporary == '\n') {
			buffer[i] = '\0';
			return;
		}
		buffer[i] = temporary;
		i++;
	}
}

static void command_help(void)
{
	terminal_writestring("Commands\n"
		"\n"
		" - help: This help message.\n"
		" - exit: Exit the Developer Command.\n"
		" - listfiles: List some files in a directory.\n"
		" - panic: Cause a kernel panic.\n" "\n");
}

static void command_listfiles(void)
{
	char directory_buf[128];
	contents_t filelist[12];
	int retval;

	terminal_writestring("Please enter a directory?\n");
	command_gets(directory_buf);
	retval = list_contents("/", filelist, sizeof(filelist));
	if (retval == 0) {
#define listname(idx) if (filelist[idx].filename) terminal_writestring(filelist[idx].filename); terminal_writestring("\n");
		for (int i = 0; i < 12; i++) {
			listname(i);
		}
#undef listname
	} else {
		terminal_writestring("Something bad happened\n");
	}
}

static void command_panic(void)
{
	char panic_buf[32];

	terminal_writestring("Please enter a panic reason?\n");
	command_gets(panic_buf);
	panic("%s", panic_buf);
}

static void command_unknown(void)
{
	terminal_writestring
		("Unknown command. Try 'help' for some commands or re-enter your command a couple more times.\n");
}

static void run_command(const char* command_args)
{
	if (strcmp(command_args, "help") == 0)
		command_help();
	else if (strcmp(command_args, "listfiles") == 0)
		command_listfiles();
	else if (strcmp(command_args, "panic") == 0)
		command_panic();
	else
		command_unknown();
}

void go_command(void)
{
	char command_buf[4096];

	command_initialize();
	for (;;) {
		terminal_writestring(COMMAND_PS1);
		command_gets(command_buf);
		if (strcmp(command_buf, "exit") == 0)
			return;
		run_command(command_buf);
	}
}

#endif
