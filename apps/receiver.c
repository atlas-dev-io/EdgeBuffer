#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <unistd.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socketvar.h>


int
main(int argc, const char *argv[])
{
  if (argc != 2) 
  {
    printf("Incorrect number of parameters\n");
    exit(1);
  }

  // create a tcp socket
  int sockfd = socket(AF_INET, SOCK_STREAM, 0);
  if(sockfd < 0)
  {
    perror("socket");
    exit(-1);
  }

  // Bind IP and port
  struct sockaddr_in host_addr;

  host_addr.sin_family = AF_INET;
  host_addr.sin_port = htons(atoi(argv[1]));
  host_addr.sin_addr.s_addr = htonl(INADDR_ANY);

  bind(sockfd, (const struct sockaddr *) &host_addr, sizeof(host_addr));

  // Set up a listener      the queue has a maximum capacity of 5
  listen(sockfd, 5);

  // Waiting to accept client connection requests
  struct sockaddr_in client;
  socklen_t client_len = sizeof(client);

  int connect_fd = accept(sockfd, (struct sockaddr *) &client, &client_len);
  char buf[128] = {0};

  // The server begins receiving data
  while (1)
  {
    ssize_t n = read(connect_fd, buf, sizeof(buf) - 1);

    if (n > 0)
    {
      // Data read successfully
      printf("recv from [%s], data is [%s]\n ", inet_ntoa(client.sin_addr), buf);
      bzero(buf, sizeof(buf));
    }
    else if(n == 0)
    {
      // The remote end actively closed the connection
      printf("Client [%s] disconnected\n", inet_ntoa(client.sin_addr));
      break;
    }
    else 
    {
      // Read error
      perror("read error");
      break;
    }
  }

  close(connect_fd);
  close(sockfd);

  return 0;
}

