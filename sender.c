#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>


#define MSG_UNSEND 0
#define MSG_SEND_SUCCESS 1


int
main(int argc, char *argv[])
{
  // Ignore the SIGPIPE signal
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_IGN;
  sigemptyset(&sa.sa_mask);
  if(sigaction(SIGPIPE, &sa, NULL))
  {
    perror("sigaction");
    exit(EXIT_FAILURE);
  }

  // Check the number of parameters
  if (argc != 3)
  {
    printf("Incorrect number of parameters\n");
    exit(EXIT_FAILURE);
  }

  // Fill in dest_addr
  struct sockaddr_in dest_addr;
  memset(&dest_addr, 0, sizeof(dest_addr));

  dest_addr.sin_family = AF_INET;
  dest_addr.sin_addr.s_addr = inet_addr(argv[1]);
  dest_addr.sin_port = htons(atoi(argv[2]));

  int sockfd = -1;

	char buf[128] = {0};

  // Simulated data
  int msg_id = 0;

  while(1)
	{
    memset(buf, 0, sizeof(buf));
   
    snprintf(buf, sizeof(buf), "sensor_data, id = %d\n", msg_id++);

    int send_ok = MSG_UNSEND;

    if(sockfd == -1)
    {
      sockfd = socket(AF_INET, SOCK_STREAM, 0);
      if (sockfd == -1)
      {
        perror("Client failed to obtain sockfd");
      }
      else if(sockfd >= 0)
      {
        int conn_ret = connect(sockfd, (const struct sockaddr *) &dest_addr, sizeof(dest_addr));
        if (conn_ret != 0)
        {
          perror("connect failed");
          close(sockfd);
          sockfd = -1;
        }
        else
        {
          printf("connect to server\n");
        }
      }
    }


    // Using an if statement here is better than using an else statement
    if(sockfd != -1)
    {
      ssize_t send_ret = send(sockfd, buf, strlen(buf), 0);

      if (send_ret == -1)
      {
        if (errno == EPIPE || errno == ECONNRESET) 
        {
          perror("The server has closed the connection or disconnected unexpectedly");
          close(sockfd);
          sockfd = -1;
        }
        else
        {
          perror("unknown error occurred");
          close(sockfd);
          sockfd = -1;
        }
      }
      else if((size_t)send_ret == strlen(buf))
      {
        send_ok = MSG_SEND_SUCCESS;
        printf("[SENT] %s", buf);
      }
      else
      {
        fprintf(stderr, "Partial send (%zd/%zu bytes sent).\n", send_ret, strlen(buf));
        close(sockfd);
        sockfd = -1;
      }
    }

    if(send_ok == MSG_UNSEND)
    {
      // TODO:Save unsent data to a file (implemented in cache.c)
      
      printf("[CACHE] %s", buf);
    }

    sleep(1);
  }
  return 0;
}
