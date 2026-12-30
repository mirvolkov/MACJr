# logging: the system log (/dev/log, LOGVIEWER, LOG/upython.LOG on the card)
# the way CPython's module of this name is used:
#
#   import logging
#   log = logging.getLogger("gps")      # the name is the record's tag
#   log.info("fix after %d s", 40)      # debug, info, warning, error, critical
#   logging.warning("no tag")
#
# setLevel() drops what is less severe. The firmware dates the records. No
# handlers, formatters or files: basicConfig() takes only level=.
import macjr

DEBUG, INFO, WARNING, ERROR, CRITICAL = 10, 20, 30, 40, 50

_loggers = {}


class Logger:
    def __init__(self, name):
        self.name = name
        self.level = 0  # 0: as the root logger's

    def setLevel(self, level):
        self.level = level

    def isEnabledFor(self, level):
        return level >= (self.level or root.level)

    def log(self, level, msg, *args):
        if self.isEnabledFor(level):
            text = str(msg)
            if args:
                text = text % args
            # the log's own levels: 0 error, 1 warning, 2 info, 3 debug
            n = 0 if level >= ERROR else 1 if level >= WARNING else 2 if level >= INFO else 3
            macjr.log(n, "" if self is root else self.name, text)

    def debug(self, msg, *args):
        self.log(DEBUG, msg, *args)

    def info(self, msg, *args):
        self.log(INFO, msg, *args)

    def warning(self, msg, *args):
        self.log(WARNING, msg, *args)

    def error(self, msg, *args):
        self.log(ERROR, msg, *args)

    def critical(self, msg, *args):
        self.log(CRITICAL, msg, *args)


root = Logger("root")
root.level = DEBUG  # everything, unlike CPython's WARNING: it all goes to a file

debug = root.debug
info = root.info
warning = root.warning
error = root.error
critical = root.critical


def getLogger(name=None):
    if not name:
        return root
    if name not in _loggers:
        _loggers[name] = Logger(name)
    return _loggers[name]


def basicConfig(level=None):
    if level is not None:
        root.setLevel(level)
