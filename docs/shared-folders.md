# Shared folders

[한국어](shared-folders.ko.md)

Files can open folders that other computers share: Windows computers, Macs, network disks (NAS)
and other computers with Samba. You see and copy what's in them as in your own folders.

## Open one

1. In Files, press **Shared folder…** at the left.
2. Under **Nearby**, choose the computer. If it isn't there, type its name or its address, such as
   `192.168.0.7`, in **Computer**.
3. Type the **User name** and **Password** you have on that computer. Leave both empty to go in as
   a guest, where that computer lets guests in.
4. Type the folder's name in **Shared folder**, or leave it empty to choose from a list.
5. Press **Open**.

The folder is then at the left, with ⏏ beside it. Press ⏏ to close it. It stays in the list, and a
click opens it again.

**The first time**, Files may say **Something has to be installed first**. Shared folders are opened
with Samba, which isn't part of the desktop. An administrator can press **Install**; it's about 140 MB.

## Good to know

- **Deleting there is for good.** There's no Trash on the other computer, and Undo can't bring it back.
  Files asks first.
- To open a file in an app, Files first makes a copy of it here. Changes to that copy don't go back by
  themselves: copy the file there again.
- On Windows, the password is the account's own, not the PIN.
- SMB1, the oldest way of sharing, isn't used, because it isn't safe. A network disk that offers
  only SMB1 has to be set to SMB2 or SMB3 first.

## Remembered passwords

Tick **Remember the password** to be asked only once. It's kept in the keychain, which has a password
of its own. You choose that the first time, and are asked for it once after each login. If you forget
it, the passwords in the keychain are lost. Your files aren't.

To undo it, right-click the folder at the left and choose **Forget its password**. **Remove from the
list** takes the folder away from here and changes nothing in it.

## "Use the password for … there?"

Files asks this when a computer answers at the address, but may not be the one you mean. The reason
can be another network, a new address, or a firewall that keeps the answer out.

- At home, after a change to the network or with the firewall on: usually **Use the Password**.
- On a network that isn't yours, such as a café's: **Cancel**.

## What's told to the network

Files looks for computers when you press **Shared folder…**, and again for a moment when it opens a
folder you chose under **Nearby** or can't reach one. The question says only that somebody looks for
shared folders: no name, no password. Your computer doesn't show itself to others.

## When it doesn't work

| Files says | What to try |
|---|---|
| No computers were found | Type the name or the address. On Windows, turn on Network discovery, and set your home network to Private |
| … The firewall is on, and may keep their answers out | Type the name or the address |
| That computer can't be found, or doesn't answer | Is it on and awake, and on the same network? Is file sharing on? Try its address |
| The name or the password isn't right, or … | Try the user name as `COMPUTER\name`, or the email address of a Microsoft account |
| That computer shares no folder of that name | Leave **Shared folder** empty and choose from the list |
| That computer doesn't say which folders it shares | Type the folder's name |
| Its password isn't in the keychain any more | Open the folder and type the password again |
| The connection to … was lost | Click the folder at the left to open it again |
